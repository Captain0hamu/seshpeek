#!/usr/bin/env python3
"""Export a built .#portable with its actual static closure and source materials.

Usage: python3 tools/export-portable.py STORE_OUTPUT NEW_DIRECTORY [--archive]
Requires Nix and Python on the exporting host, not on the runtime host.
The generated relink.sh needs only a compatible x86_64 GNU ld and a POSIX shell.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tarfile
import zipfile
from materials_context import RECIPE, tree_hash, validate_provenance


def run(*args):
    return subprocess.check_output(args, text=True).strip()


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n")


def derivation(path):
    data = json.loads(run("nix", "derivation", "show", str(path)))
    return next(iter(data.get("derivations", data).values()))


def attrs(drv):
    return drv.get("structuredAttrs", drv["env"])


def words(value):
    return value if isinstance(value, list) else shlex.split(value or "")


def store_root(path):
    return Path("/nix/store") / Path(path).parts[3]


def ensure(path):
    if not path.exists():
        subprocess.run(["nix-store", "--realise", str(store_root(path))], check=True)
    if not path.exists():
        raise RuntimeError(f"Missing source material: {path}")


def copy(source, target):
    ensure(source)
    target.parent.mkdir(parents=True, exist_ok=True)
    if source.is_dir():
        shutil.copytree(source, target, symlinks=True)
        writable(target)
    else:
        shutil.copyfile(source, target)
        target.chmod(0o644)


def writable(directory):
    for path in [directory] + list(directory.rglob('*')):
        if not path.is_symlink():
            path.chmod(0o755 if path.is_dir() or path.stat().st_mode & 0o111 else 0o644)


LICENSE_NAME = re.compile(r"(^|/)(copying[^/]*|copyright[^/]*|licen[cs]e[^/]*|notice[^/]*|authors[^/]*|legal[^/]*|patents[^/]*|unlicense|public.domain[^/]*)(/|$)", re.I)


def notices(source, destination):
    """Copy verbatim license files; all per-file notices also remain in full source."""
    found = []

    def save(name, data):
        parts = Path(name).parts
        if not parts or '..' in parts or Path(name).is_absolute():
            raise RuntimeError(f"Unsafe archive member: {name}")
        target = destination / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        found.append(name)

    if source.is_dir():
        for file in sorted(source.rglob('*')):
            name = str(file.relative_to(source))
            if file.is_file() and not file.is_symlink() and LICENSE_NAME.search(name):
                save(name, file.read_bytes())
    elif zipfile.is_zipfile(source):
        with zipfile.ZipFile(source) as archive:
            for name in archive.namelist():
                if not name.endswith('/') and LICENSE_NAME.search(name):
                    save(name, archive.read(name))
    elif tarfile.is_tarfile(source):
        with tarfile.open(source) as archive:
            for member in archive:
                if member.isfile() and LICENSE_NAME.search(member.name):
                    save(member.name, archive.extractfile(member).read())
    return found


def deterministic_tar(source, target):
    # gzip timestamp and original filename must not depend on the export location.
    import gzip
    with target.open('wb') as raw, gzip.GzipFile(filename='', mode='wb', fileobj=raw, mtime=0) as gz:
        with tarfile.open(fileobj=gz, mode='w|', format=tarfile.PAX_FORMAT) as archive:
            for file in [source] + sorted(source.rglob('*')):
                info = archive.gettarinfo(str(file), arcname=str(Path(source.name) / file.relative_to(source)))
                info.uid = info.gid = info.mtime = 0
                info.uname = info.gname = ''
                info.mode = 0o755 if file.is_dir() or file.stat().st_mode & 0o111 else 0o644
                if info.isfile():
                    with file.open('rb') as stream:
                        archive.addfile(info, stream)
                else:
                    archive.addfile(info)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('package', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--archive', action='store_true', help='also create deterministic .tar.gz')
    parser.add_argument('--linker', type=Path, help='prebuilt .#portable-linker out (otherwise build pinned target)')
    parser.add_argument('--skip-nixpkgs-source', action='store_true',
                        help='skip the large pinned nixpkgs source archive for non-release verification')
    args = parser.parse_args()
    package = args.package.resolve()
    output = args.output.absolute()
    output.mkdir(parents=True, exist_ok=False)
    records = list(package.glob('share/*/relink/ld-command.json'))
    if len(records) != 1:
        raise RuntimeError('Expected exactly one portable link record')
    original = json.loads(records[0].read_text())
    executable = Path(original[original.index('-o') + 1]).name
    relink = output / 'relink'
    shutil.copytree(records[0].parent, relink)
    writable(relink)
    copy(package / 'bin' / executable, output / 'bin' / executable)
    (output / 'bin' / executable).chmod(0o755)
    for entry in (package / 'bin').iterdir():
        if entry.is_symlink() and entry.resolve() == (package / 'bin' / executable).resolve():
            (output / 'bin' / entry.name).symlink_to(executable)
    for directory in ('bash-completion', 'zsh', 'fish'):
        if (package / 'share' / directory).is_dir():
            copy(package / 'share' / directory, output / 'share' / directory)
    application_drv = run('nix-store', '--query', '--deriver', str(package))
    closure_data = json.loads(run('nix', 'derivation', 'show', '--recursive', application_drv))
    closure = closure_data.get('derivations', closure_data)
    app = derivation(application_drv)
    application_source = Path(attrs(app)['src'])
    verification_source = Path(attrs(app).get('verificationSource', ''))
    if not str(verification_source).startswith('/nix/store/'):
        raise RuntimeError('Portable derivation must record verificationSource as an explicit store input')
    ensure(application_source)
    ensure(verification_source)
    for filename in ('export-portable.py', 'materials_context.py'):
        if (Path(__file__).resolve().parent / filename).read_bytes() != (verification_source / 'tools' / filename).read_bytes():
            raise RuntimeError('Exporter must match the actual verificationSource snapshot: ' + filename)
    capture = json.loads((relink / 'capture-tool.json').read_text())
    capture_path = verification_source / 'cmake/capture_link.py'
    if (capture.get('path') != str(capture_path)
            or capture.get('sha256') != hashlib.sha256(capture_path.read_bytes()).hexdigest()):
        raise RuntimeError('Capture tool does not match the recorded verificationSource')
    linker_package = args.linker
    if linker_package is None:
        linker_package = Path(run('nix', 'build', f'path:{application_source}#portable-linker^out',
                                  '--no-link', '--print-out-paths'))
    linker_package = linker_package.resolve()
    linker_drv = run('nix-store', '--query', '--deriver', str(linker_package))
    linker_data = json.loads(run('nix', 'derivation', 'show', '--recursive', linker_drv))
    closure.update(linker_data.get('derivations', linker_data))
    write_json(output / 'build/derivation-closure.json', {'derivations': closure})
    copy(linker_package / 'bin/ld', relink / 'tools/ld')
    (relink / 'tools/ld').chmod(0o755)
    elf = run('readelf', '-l', '-d', str(relink / 'tools/ld'))
    if 'INTERP' in elf or '(NEEDED)' in elf:
        raise RuntimeError('The supporting linker must itself be fully static')
    by_output = {}
    for drv_name, drv in closure.items():
        for value in drv['outputs'].values():
            path = value.get('path', '')
            if path:
                by_output[path if path.startswith('/') else '/nix/store/' + path] = (
                    drv_name if drv_name.startswith('/') else '/nix/store/' + drv_name, drv)
    trace = (relink / 'link-trace.txt').read_text().splitlines()
    link_map = (relink / 'link.map').read_text()
    selected = {}
    for archive, member in re.findall(r'(/nix/store/[^\s()]+\.a)\(([^)]+)\)', link_map):
        selected.setdefault(archive, set()).add(member)
    inputs = sorted(set(line.strip() for line in trace if line.startswith('/nix/store/')))
    if not inputs or any(not name.endswith(('.a', '.o')) for name in inputs):
        raise RuntimeError('Expected a complete static archive/object linker trace')
    translations = {}
    components = {}
    compile_inputs = {}
    tool_components = set()
    # Include the supporting linker source and conservative runtime library sources.
    pending = [str(linker_package)]
    while pending:
        root = pending.pop()
        drv_path, drv = by_output[root]
        if drv_path in tool_components:
            continue
        tool_components.add(drv_path)
        components.setdefault(drv_path, [])
        attributes = attrs(drv)
        for value in words(attributes.get('buildInputs', [])) + words(attributes.get('propagatedBuildInputs', [])):
            if value in by_output:
                pending.append(value)
    for name in inputs:
        source = Path(name)
        target = relink / 'inputs' / source.relative_to('/nix/store')
        copy(source, target)
        translations[name] = str(target.relative_to(relink))
        root = store_root(source)
        if str(root) not in by_output:
            raise RuntimeError(f'No derivation for {root}')
        drv_path, _ = by_output[str(root)]
        components.setdefault(drv_path, []).append(name)
    header_record = relink / 'header-dependencies.txt'
    if header_record.exists():
        for name in header_record.read_text().splitlines():
            name = name.strip()
            if not name.startswith('/nix/store/'):
                continue
            root = store_root(name)
            if root in (application_source, verification_source):
                if not Path(name).is_file():
                    raise RuntimeError(f'Missing recorded source/header input: {name}')
                continue
            if str(root) not in by_output:
                raise RuntimeError(f'No derivation for included header {name}')
            drv_path, _ = by_output[str(root)]
            components.setdefault(drv_path, [])
            compile_inputs.setdefault(drv_path, set()).add(name)

    # Replace every library reference, not only direct pkg-config arguments.
    library_names = {}
    for name in inputs:
        library_names.setdefault(Path(name).name, []).append(name)
    command = []
    skip = False
    for arg in original[1:]:
        if skip:
            skip = False
            continue
        if arg in ('-plugin', '-rpath', '--rpath'):
            skip = True
        elif arg.startswith(('-plugin-opt=', '-L')):
            continue
        elif arg.startswith('-l'):
            candidates = library_names.get('lib' + arg[2:] + '.a', [])
            if len(candidates) != 1:
                raise RuntimeError(f'Ambiguous/untraced library: {arg}: {candidates}')
            command.append(translations[candidates[0]])
        elif arg in translations:
            command.append(translations[arg])
        elif re.match(r'CMakeFiles/[^/]+\.dir/', arg):
            command.append('objects/' + arg.split('.dir/', 1)[1])
        elif '/nix/store/' in arg or '/build/' in arg:
            raise RuntimeError(f'Untranslated linker argument: {arg}')
        else:
            command.append(arg)
    (relink / 'relink.sh').write_text(
        '#!/bin/sh\nset -eu\ncd -- "$(dirname -- "$0")"\n'
        '# Replace any inputs/*.a in place to relink against your modified library.\n'
        '# LD may name another compatible GNU x86_64 ELF linker. No Nix required.\n'
        'exec "${LD:-./tools/ld}" -z relro -z now ' + shlex.join(command) + ' "$@"\n')
    (relink / 'relink.sh').chmod(0o755)

    source = application_source
    copy(source, output / 'source/application')
    copy(verification_source, output / 'source/verification')
    copy(verification_source / 'cmake/verify_relink.sh', output / 'verify-relink.sh')
    provenance = {'protocol': 1, 'layout': 'split-source'}
    for name, snapshot in [('application', application_source), ('verification', verification_source)]:
        revision = attrs(app).get(name + 'Revision', '')
        if not re.fullmatch(r'[0-9a-f]{40}', revision):
            raise RuntimeError(f'Derivation must record exact {name}Revision')
        provenance[name] = {'store_path': str(snapshot), 'revision': revision,
                            'tree_sha256': tree_hash(output / 'source' / name)}
    write_json(output / 'build/provenance.json', provenance)
    (output / 'build/rebuild.sh').write_text(RECIPE)
    if not (output / 'source/application/LICENSE').is_file():
        raise RuntimeError('Application source must contain the approved LICENSE; rebuild first')
    copy(source / 'LICENSE', output / 'LICENSE')
    # All pinned recipes, hooks and patch definitions, not just library names.
    if not args.skip_nixpkgs_source:
        nixpkgs = Path(run('nix', 'eval', '--impure', '--raw', '--expr',
            f'(builtins.getFlake "path:{source}").inputs.nixpkgs.outPath'))
        deterministic_tar(nixpkgs, output / 'source/nixpkgs.tar.gz')
    write_json(output / 'build/application-derivation.json', app)
    copy(verification_source / 'tools/export-portable.py', output / 'build/export-portable.py')
    copy(verification_source / 'tools/materials_context.py', output / 'build/materials_context.py')
    validate_provenance(output)
    inventory = []
    copied = set()
    for drv_path, linked in sorted(components.items()):
        drv = closure.get(Path(drv_path).name, closure.get(drv_path))
        attributes = attrs(drv)
        name = drv['name']
        print(f'Exporting {name}', flush=True)
        write_json(output / 'build' / (Path(drv_path).name + '.json'), drv)
        sources = words(attributes.get('src', '')) + words(attributes.get('srcs', ''))
        patches = words(attributes.get('patches', ''))
        if not sources:
            raise RuntimeError(f'No corresponding source recorded for {name}')
        # Inputs include local patches, generated configuration and setup hooks.
        local = drv.get('inputs', {}).get('srcs', drv.get('inputSrcs', []))
        materials = sources + patches + [p if p.startswith('/') else '/nix/store/' + p for p in local]
        license_files = []
        for item in dict.fromkeys(materials):
            path = Path(item)
            if not str(path).startswith('/nix/store/'):
                raise RuntimeError(f'Non-store source material: {path}')
            target = output / 'source/inputs' / path.name
            if item not in copied:
                copy(path, target)
                copied.add(item)
            if item in sources:
                license_files.extend(str(Path(path.name) / f) for f in notices(target, output / 'notices' / path.name))
        if not license_files and attributes.get('pname') != 'sqlite':
            raise RuntimeError(f'No actual source license files found for {name}; review source')
        kind = 'linked' if linked else ('header' if compile_inputs.get(drv_path) else 'linker-support')
        inventory.append({'name': name, 'version': attributes.get('version'), 'kind': kind,
                          'derivation': drv_path, 'link_inputs': linked,
                          'extracted_archive_members': {file: sorted(selected.get(file, [])) for file in linked if file.endswith('.a')},
                          'compile_inputs': sorted(compile_inputs.get(drv_path, [])),
                          'supporting_linker_or_conservative_dependency': drv_path in tool_components,
                          'supporting_dependency_of': [linker_drv] if drv_path in tool_components else [],
                          'supporting_tool_inputs': [str(linker_package / 'bin/ld')] if drv_path == linker_drv else [],
                          'sources': sources, 'patches': patches, 'materials': materials,
                          'notice_files': license_files,
                          'scope': 'Actual application link/header inputs or conservatively included supporting-linker dependencies, '
                                   'as identified by the separate fields. Full source retains per-file notices, including bundled code.'})
    write_json(output / 'inventory.json', inventory)
    notice_root = output / 'notices'
    # These full texts come from the exported pinned sources, not fetched web pages.
    lgpl3 = next(notice_root.rglob('COPYING.LESSERv3'))
    gpl3 = next(p for p in notice_root.rglob('COPYING3') if 'gcc-16' in str(p))
    copy(lgpl3, notice_root / 'LGPL-3.0.txt')
    copy(gpl3, notice_root / 'GPL-3.0.txt')
    (output / 'LICENSE-ROUTE.txt').write_text(
        'The application source remains under its MITNC-1.0 LICENSE. Third-party code retains\n'
        'its own terms and notices. No blanket legal-compliance certification is made.\n\n'
        'For LGPL-2.1-or-later components, this static combination uses the permitted\n'
        'LGPL version 3 route, not an LGPL-2.1-only assumption; OpenSSL is Apache-2.0.\n'
        'Full LGPL-3.0 and its referenced GPL-3.0 texts are supplied in notices/, alongside\n'
        'the original LGPL-2.1-or-later notices and all source-level licensing statements.\n'
        'The full application source, unstripped application objects, library archives,\n'
        'exact library sources/patches, build recipes and replacement/relink command\n'
        'are supplied together. Library modification and debugging/reverse engineering\n'
        'for those modifications are permitted. GCC runtime exception text is preserved\n'
        'from GCC source (COPYING.RUNTIME); do not treat GCC runtime as unqualified GPL.\n'
        'Broad source packages also contain tools/tests with different licenses. Their\n'
        'presence in source/notices does not assert that they were linked: use link.map.\n')
    (output / 'README.txt').write_text(
        'Linux x86_64 static distribution materials\n\n'
        f'bin/{executable} is the standalone executable. Supporting materials are not runtime dependencies.\n'
        'Application license: LICENSE. Third-party terms are not replaced by that license.\n'
        'inventory.json maps actual linker inputs to exact source archives/trees, patches and notices.\n'
        'notices/ contains verbatim upstream license/notice files. Full source/inputs retains all\n'
        'per-file copyright notices and vendored code; consult those as well. SQLite library code\n'
        'has its public-domain dedication in LICENSE.md and source headers in the supplied source.\n'
        'build/ contains exact Nix derivations (flags, patch/configure hooks and inputs).\n'
        'source/nixpkgs.tar.gz contains the pinned recipes; source/application/ has flake.lock.\n'
        'For the pinned two-root build: sh build/rebuild.sh (requires Nix).\n'
        'Copied path inputs can rebuild, but cannot be re-exported without exact Git revisions.\n'
        'build/provenance.json records both actual derivation source inputs and their tree hashes.\n'
        'The exported application tree is already Git-visible staging output; no Git repository is needed.\n'
        'For relinking: sh relink/relink.sh (uses the shipped static GNU ld, no Nix/compiler required).\n'
        f'For synthetic verification: sh verify-relink.sh {executable} (Python3, cc, ar, nm, objcopy required).\n'
        'Verification tests both pristine archives and a modified GLib function wrapper;\n'
        'it never modifies the shipped inputs. These tools/tests are not runtime dependencies.\n'
        'An LD override requires a compatible linker. Debian\'s older ld failed offline tests;\n'
        'the exact failure mechanism was not diagnosed. Use the shipped verified linker.\n'
        'The supporting ld tool is GPL-3.0-or-later, separate from the MITNC-1.0 application; its\n'
        'corresponding source, patches and recipes and conservative dependencies are included.\n'
        f'The result is relink/{executable}. Replace the desired archive under relink/inputs with a\n'
        'compatible modified build, then run the same command. Application objects are unstripped.\n'
        'relink/link.map and link-trace.txt identify original archives and selected members.\n'
        'The recorded GCC expansion is retained; relink.sh removes compiler plugins/search paths\n'
        'and substitutes shipped archives/startup objects. No LTO objects are used.\n'
        'You may modify LGPL libraries and relink this application, including debugging such\n'
        'modifications. Nothing in this distribution restricts reverse engineering for that purpose.\n'
        'Source changes applied by the distributor are recorded in patches and derivation hooks.\n')
    subprocess.run(['sh', str(relink / 'relink.sh')], check=True)
    subprocess.run([str(relink / executable), '--version'], check=True)
    # Relink output is a verification product, not an input to reproducible materials.
    (relink / executable).unlink()
    hashes = []
    for file in sorted(output.rglob('*')):
        if file.is_file() and not file.is_symlink() and '__pycache__' not in file.parts:
            with file.open('rb') as stream:
                digest = hashlib.file_digest(stream, 'sha256').hexdigest()
            hashes.append(digest + '  ' + str(file.relative_to(output)))
    for cache in sorted(output.rglob('__pycache__'), reverse=True):
        if cache.is_dir():
            shutil.rmtree(cache)
    (output / 'SHA256SUMS').write_text('\n'.join(hashes) + '\n')
    if args.archive:
        archive = output.with_name(output.name + '.tar.gz')
        if archive.exists():
            raise FileExistsError(archive)
        deterministic_tar(output, archive)
        print(archive)
    print(f'Exported {len(inventory)} source components, {len(inputs)} linker inputs to {output}')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Synthetic release-build contracts, not real artifact compatibility evidence."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import types
import unittest


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from materials_context import RECIPE, tree_hash


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='release-')
        self.addCleanup(self.temp.cleanup)
        self.base = Path(self.temp.name)
        home = self.base / 'home'
        home.mkdir(mode=0o700)
        self.env = dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=str(home / 'config'),
                        XDG_DATA_HOME=str(home / 'data'), XDG_CACHE_HOME=str(home / 'cache'),
                        ZDOTDIR=str(home))
        # These assets are shell-script fixtures, not foreign-architecture ELF.
        # Exercise the fixed release target on any native test runner; the CLI
        # and process suites still execute the runner's actual architecture.
        commands = self.base / 'fixture-bin'
        commands.mkdir(mode=0o700)
        uname = commands / 'uname'
        uname.write_text('#!/bin/sh\ncase "$1" in\n'
                         '  -s) echo Linux;;\n  -m) echo x86_64;;\n'
                         '  -r) echo 6.18.0-synthetic;;\n  *) exit 2;;\nesac\n')
        uname.chmod(0o700)
        self.env['PATH'] = str(commands) + os.pathsep + os.environ.get('PATH', '/usr/bin:/bin')
        self.project = self.base / 'project'
        (self.project / 'tools').mkdir(parents=True)
        (self.project / 'LICENSE').write_text('Synthetic MIT license fixture\n')
        self.config = {
            'schema_version': 1, 'name': 'seshpeek', 'legacy_name': 'bsess',
            'version': '0.3.0', 'repository': 'Captain0hamu/seshpeek',
            'env_prefix': 'SESHPEEK', 'runtime_namespace': 'bsess',
            'supported_targets': ['linux-x86_64'],
        }
        self.save_config()
        self.tool = ROOT / 'tools/build-release.py'
        self.installer = self.base / 'install.sh'
        self.binary = self.base / 'seshpeek'
        self.binary.write_text('#!/bin/sh\necho "seshpeek 0.3.0"\n')
        self.binary.chmod(0o755)
        self.materials = self.base / 'materials'
        self.materials.mkdir()
        files = {
            'bin/seshpeek': self.binary.read_text(),
            'LICENSE': (self.project / 'LICENSE').read_text(),
            'README.txt': 'Synthetic support materials\n',
            'relink/relink.sh': '#!/bin/sh\nexit 0\n',
            'relink/link.map': 'synthetic link map\n',
            'relink/link-trace.txt': '/nix/store/test-lib/lib/libfixture.a\n',
            'relink/objects/main.o': 'synthetic object\n',
            'relink/inputs/test-lib/lib/libfixture.a': 'synthetic archive\n',
            'source/application/LICENSE': (self.project / 'LICENSE').read_text(),
            'source/application/release.json': json.dumps(self.config),
            'source/application/flake.lock': '{}\n',
            'source/nixpkgs.tar.gz': 'synthetic recipes archive\n',
            'build/application-derivation.json': '{}\n',
            'build/test.drv.json': '{}\n',
            'source/inputs/test-src/source.c': '/* synthetic */\n',
            'notices/test-src/COPYING': 'Synthetic LGPL notice fixture only\n',
        }
        for name, value in files.items():
            path = self.materials / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(value)
        inventory = [{
            'name': 'fixture-1', 'version': '1', 'kind': 'linked', 'derivation': '/nix/store/test.drv',
            'link_inputs': ['/nix/store/test-lib/lib/libfixture.a'],
            'sources': ['/nix/store/test-src'], 'patches': [],
            'materials': ['/nix/store/test-src'], 'notice_files': ['test-src/COPYING'],
        }]
        (self.materials / 'inventory.json').write_text(json.dumps(inventory))
        self.refresh_hashes()
        self.output = self.base / 'release'

    def save_config(self):
        (self.project / 'release.json').write_text(json.dumps(self.config))

    def refresh_hashes(self):
        lines = []
        for path in sorted(self.materials.rglob('*')):
            if path.is_file() and not path.is_symlink() and path.name != 'SHA256SUMS':
                lines.append(hashlib.sha256(path.read_bytes()).hexdigest() + '  ' + str(path.relative_to(self.materials)))
        (self.materials / 'SHA256SUMS').write_text('\n'.join(lines) + '\n')

    def run_tool(self, *args, ok=True, legacy=True):
        result = subprocess.run([shutil.which('python3'), str(self.tool),
                                 '--source-dir', str(self.project), '--output-file', str(self.installer),
                                 *(['--legacy-materials'] if legacy else []), *map(str, args)],
                                env=self.env, text=True, capture_output=True)
        if ok:
            self.assertEqual(result.returncode, 0, result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
        return result

    def build(self, ok=True, output=None):
        return self.run_tool('--binary', self.binary, '--materials', self.materials,
                             '--output', output or self.output, ok=ok)

    def test_generation_check_and_config_authority(self):
        self.run_tool('--generate')
        self.run_tool('--check')
        self.config['version'] = '0.3.1'
        self.save_config()
        self.assertIn('stale', self.run_tool('--check', ok=False).stderr)
        self.run_tool('--generate')
        self.run_tool('--check')
        self.assertIn("DEFAULT_VERSION='0.3.1'", self.installer.read_text())

    def split_materials(self):
        verification = self.materials / 'source/verification'
        for name in ('cmake/capture_link.py', 'cmake/verify_relink.sh',
                     'tests/test_release.py', 'flake.nix'):
            path = verification / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('# Synthetic verification fixture\n')
        application = self.materials / 'source/application'
        for name in ('tests/test_cli.cpp', 'tests/register_tests.cmake'):
            path = application / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('# Synthetic application test fixture\n')
        attrs = {'src': '/nix/store/fixture-application', 'verificationSource': '/nix/store/fixture-verification'}
        attrs.update(applicationRevision='a' * 40, verificationRevision='a' * 40)
        for name in ('application', 'verification'):
            (self.materials / 'source' / name / 'flake.lock').write_text(json.dumps({
                'nodes': {'nixpkgs': {'locked': {'rev': 'b' * 40, 'type': 'github'}}}}))
        (self.materials / 'build/application-derivation.json').write_text(json.dumps({'env': attrs}))
        provenance = {'protocol': 1, 'layout': 'split-source'}
        for name, attr in [('application', 'src'), ('verification', 'verificationSource')]:
            provenance[name] = {'store_path': attrs[attr], 'revision': 'a' * 40,
                                'tree_sha256': tree_hash(self.materials / 'source' / name)}
        (self.materials / 'build/provenance.json').write_text(json.dumps(provenance))
        (self.materials / 'build/rebuild.sh').write_text(RECIPE)
        tool = verification / 'cmake/capture_link.py'
        (self.materials / 'relink/capture-tool.json').write_text(json.dumps({
            'path': attrs['verificationSource'] + '/cmake/capture_link.py',
            'sha256': hashlib.sha256(tool.read_bytes()).hexdigest()}))
        self.refresh_hashes()

    def package_split(self, ok=True):
        return self.run_tool('--binary', self.binary, '--materials', self.materials,
                             '--output', self.output, legacy=False, ok=ok)

    def test_new_exports_require_split_provenance(self):
        self.assertIn('provenance.json', self.package_split(ok=False).stderr)

    def test_split_source_provenance_and_recipe(self):
        self.split_materials()
        self.package_split()

    def test_split_source_tree_tampering_rejected_after_manifest_refresh(self):
        self.split_materials()
        (self.materials / 'source/verification/tests/test_release.py').write_text('# Changed\n')
        self.refresh_hashes()
        self.assertIn('provenance', self.package_split(ok=False).stderr)

    def test_split_source_application_tests_tampering_rejected(self):
        self.split_materials()
        (self.materials / 'source/application/tests/test_cli.cpp').write_text('// Changed\n')
        self.refresh_hashes()
        self.assertIn('provenance', self.package_split(ok=False).stderr)

    def test_missing_application_test_material_rejected(self):
        self.split_materials()
        (self.materials / 'source/application/tests/test_cli.cpp').unlink()
        provenance = self.materials / 'build/provenance.json'
        value = json.loads(provenance.read_text())
        value['application']['tree_sha256'] = tree_hash(self.materials / 'source/application')
        provenance.write_text(json.dumps(value))
        self.refresh_hashes()
        self.assertIn('Missing application material', self.package_split(ok=False).stderr)

    def test_split_source_rebuild_must_use_both_roots(self):
        self.split_materials()
        (self.materials / 'build/rebuild.sh').write_text('nix build source/application#portable\n')
        self.refresh_hashes()
        self.assertIn('two-root', self.package_split(ok=False).stderr)

    def test_split_source_capture_must_match_actual_verification_input(self):
        self.split_materials()
        capture = self.materials / 'relink/capture-tool.json'
        value = json.loads(capture.read_text())
        value['path'] = '/nix/store/unrecorded-tool/cmake/capture_link.py'
        capture.write_text(json.dumps(value))
        self.refresh_hashes()
        self.assertIn('Capture tool', self.package_split(ok=False).stderr)

    def test_generation_does_not_write_application_source(self):
        self.assertFalse((self.project / 'install.sh').exists())
        self.run_tool('--generate', '--output-file', self.project / 'install.sh', ok=False)
        self.assertFalse((self.project / 'install.sh').exists())

    def test_source_root_is_required_even_when_verification_has_metadata(self):
        env = dict(self.env)
        env.pop('SESHPEEK_SOURCE_DIR', None)
        result = subprocess.run([shutil.which('python3'), str(self.tool), '--generate',
                                 '--output-file', str(self.installer)], env=env,
                                text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('SESHPEEK_SOURCE_DIR', result.stderr)

    def test_explicit_installer_template_is_separate_from_source_metadata(self):
        template = self.base / 'custom-template.sh.in'
        template.write_text('# Synthetic @NAME@ @VERSION@\n')
        self.run_tool('--generate', '--installer-template', template)
        self.assertEqual(self.installer.read_text(), '# Synthetic seshpeek 0.3.0\n')

    def test_split_revisions_must_match_derivation(self):
        self.split_materials()
        path = self.materials / 'build/provenance.json'
        value = json.loads(path.read_text())
        value['application']['revision'] = 'b' * 40
        path.write_text(json.dumps(value))
        self.refresh_hashes()
        self.assertIn('provenance', self.package_split(ok=False).stderr)

    def test_split_nixpkgs_pin_must_match_application(self):
        self.split_materials()
        path = self.materials / 'source/verification/flake.lock'
        lock = json.loads(path.read_text())
        lock['nodes']['nixpkgs']['locked']['rev'] = 'c' * 40
        path.write_text(json.dumps(lock))
        provenance = self.materials / 'build/provenance.json'
        value = json.loads(provenance.read_text())
        value['verification']['tree_sha256'] = tree_hash(path.parent)
        provenance.write_text(json.dumps(value))
        self.refresh_hashes()
        self.assertIn('nixpkgs pins differ', self.package_split(ok=False).stderr)

    def test_reject_config_shell_injection(self):
        for field, value in [('name', "bad'; touch /tmp/never; '"),
                             ('repository', 'owner/repo\nexec bad'),
                             ('version', 'latest'), ('schema_version', 2),
                             ('supported_targets', ['linux-aarch64'])]:
            previous = self.config[field]
            self.config[field] = value
            self.save_config()
            self.run_tool('--generate', ok=False)
            self.config[field] = previous

    def test_package_and_synthetic_installer_lifecycle(self):
        self.build()
        stem = 'seshpeek-0.3.0-linux-x86_64'
        for line in (self.output / 'SHA256SUMS').read_text().splitlines():
            checksum, name = line.split('  ', 1)
            self.assertEqual(hashlib.sha256((self.output / name).read_bytes()).hexdigest(), checksum)
        self.assertEqual((self.output / stem).read_bytes(), self.binary.read_bytes())
        self.assertIn('Synthetic LGPL notice', (self.output / (stem + '.THIRD_PARTY_NOTICES')).read_text())
        with tarfile.open(self.output / (stem + '-materials.tar.gz')) as archive:
            self.assertIn(stem + '-materials/relink/objects/main.o', archive.getnames())
            self.assertTrue(all(member.mtime == 0 and member.uid == 0 for member in archive))
        prefix = self.base / 'installed'
        result = subprocess.run(['/bin/sh', str(self.output / 'install.sh'), '--prefix', str(prefix),
                                 '--artifact-dir', str(self.output), '--path', 'none'],
                                env=self.env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual('seshpeek 0.3.0\n', subprocess.check_output([str(prefix / 'bin/seshpeek')], text=True))
        result = subprocess.run(['/bin/sh', str(self.output / 'install.sh'), '--prefix', str(prefix),
                                 '--uninstall', '--path', 'none'], env=self.env,
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_reproducible_packaging(self):
        self.build()
        for path in self.materials.rglob('*'):
            if not path.is_symlink():
                os.utime(path, (12345, 12345))
        other = self.base / 'second-release'
        self.build(output=other)
        self.assertEqual({p.name: p.read_bytes() for p in self.output.iterdir()},
                         {p.name: p.read_bytes() for p in other.iterdir()})

    def test_existing_output_never_overwritten(self):
        self.output.mkdir()
        sentinel = self.output / 'keep'
        sentinel.write_text('user file')
        self.build(ok=False)
        self.assertEqual(sentinel.read_text(), 'user file')

    def test_materials_required_not_optional(self):
        self.run_tool('--binary', self.binary, '--output', self.output, ok=False)
        self.assertFalse(self.output.exists())

    def test_missing_source_and_relink_inputs(self):
        for name in ('relink/objects/main.o', 'source/inputs/test-src/source.c', 'relink/link.map'):
            path = self.materials / name
            value = path.read_bytes()
            path.unlink()
            if name.startswith('source/'):
                path.parent.rmdir()
            self.refresh_hashes()
            self.build(ok=False)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(value)
            self.refresh_hashes()

    def test_integrity_map_must_match(self):
        (self.materials / 'LICENSE').write_text('modified')
        self.assertIn('checksum mismatch', self.build(ok=False).stderr)
        self.assertFalse(self.output.exists())

    def test_unlisted_file_rejected(self):
        (self.materials / 'foreign').write_text('not in checksum map')
        self.assertIn('exactly all', self.build(ok=False).stderr)

    def test_mismatched_binary_rejected(self):
        self.binary.write_text('not the exported binary')
        self.assertIn('does not match', self.build(ok=False).stderr)

    def test_unsafe_materials_symlink_rejected(self):
        (self.materials / 'escape').symlink_to(self.binary)
        self.assertIn('symlink escapes', self.build(ok=False).stderr)

    def test_invalid_inventory_notice_path(self):
        path = self.materials / 'inventory.json'
        inventory = json.loads(path.read_text())
        inventory[0]['notice_files'] = ['../../outside']
        path.write_text(json.dumps(inventory))
        self.refresh_hashes()
        self.assertIn('Unsafe materials path', self.build(ok=False).stderr)

    def test_unsafe_manifest_path_not_followed(self):
        path = self.materials / 'SHA256SUMS'
        path.write_text(path.read_text() + '0' * 64 + '  ../outside\n')
        self.assertIn('Unsafe materials path', self.build(ok=False).stderr)

    def test_special_materials_file_rejected(self):
        os.mkfifo(self.materials / 'pipe')
        self.assertIn('Special materials file', self.build(ok=False).stderr)

    def test_output_inside_materials_rejected(self):
        self.assertIn('must not be inside', self.build(ok=False, output=self.materials / 'release').stderr)

    def test_missing_component_license_rejected(self):
        path = self.materials / 'inventory.json'
        inventory = json.loads(path.read_text())
        inventory[0]['notice_files'] = []
        path.write_text(json.dumps(inventory))
        self.refresh_hashes()
        self.assertIn('license/notice', self.build(ok=False).stderr)

    def test_material_source_config_mismatch_rejected(self):
        path = self.materials / 'source/application/release.json'
        for field, value in [('version', '0.2.0'), ('name', 'oldname'), ('repository', 'other/repository')]:
            with self.subTest(field=field):
                changed = dict(self.config, **{field: value})
                path.write_text(json.dumps(changed))
                self.refresh_hashes()
                self.assertIn('does not match current release config', self.build(ok=False).stderr)
                self.assertFalse(self.output.exists())

    def change_fixture_binary(self, script):
        self.binary.write_text(script)
        (self.materials / 'bin/seshpeek').write_bytes(self.binary.read_bytes())
        self.refresh_hashes()

    def test_actual_binary_name_and_version_mismatch_rejected(self):
        for output in ('bsess 0.3.0', 'seshpeek 0.2.0', 'seshpeek 0.3.0 extra'):
            with self.subTest(output=output):
                self.change_fixture_binary('#!/bin/sh\nprintf "%s\\n" "' + output + '"\n')
                self.assertIn('--version does not match', self.build(ok=False).stderr)
                self.assertFalse(self.output.exists())

    def test_binary_version_check_is_timeout_bounded(self):
        self.change_fixture_binary('#!/bin/sh\nexec sleep 20\n')
        # Run the tool in-process with only the version probe timing out, so
        # the bounded timeout is verified without waiting five real seconds.
        spec = importlib.util.spec_from_file_location('build_release_under_test', self.tool)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        calls = []

        def timeout_run(command, **kwargs):
            calls.append((command, kwargs))
            raise subprocess.TimeoutExpired(command, kwargs.get('timeout'))

        module.subprocess = types.SimpleNamespace(run=timeout_run,
                                                 TimeoutExpired=subprocess.TimeoutExpired)
        argv = [str(self.tool), '--source-dir', str(self.project),
                '--output-file', str(self.installer), '--legacy-materials',
                '--binary', str(self.binary), '--materials', str(self.materials),
                '--output', str(self.output)]
        previous = sys.argv
        sys.argv = argv
        stderr = io.StringIO()
        try:
            with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as caught:
                module.main()
        finally:
            sys.argv = previous
        self.assertEqual(caught.exception.code, 1)
        self.assertIn('--version timed out', stderr.getvalue())
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0][0], [str(self.binary.resolve()), '--version'])
        self.assertEqual(calls[0][1], {'capture_output': True, 'text': True,
                                       'timeout': 5, 'check': False})
        self.assertFalse(self.output.exists())

    def test_binary_check_only_passes_version_argument(self):
        self.change_fixture_binary('#!/bin/sh\n[ "$#" = 1 ] && [ "$1" = --version ] || exit 4\nprintf "seshpeek 0.3.0\\n"\n')
        self.build()
        text = (self.output / 'seshpeek-0.3.0-linux-x86_64.THIRD_PARTY_NOTICES').read_text()
        self.assertIn('https://github.com/Captain0hamu/seshpeek/releases/download/v0.3.0/seshpeek-0.3.0-linux-x86_64-materials.tar.gz', text)

    def test_license_must_equal_approved_root_license(self):
        for name in ('LICENSE', 'source/application/LICENSE'):
            with self.subTest(name=name):
                path = self.materials / name
                original = path.read_bytes()
                path.write_text('Not the approved MIT license')
                self.refresh_hashes()
                self.assertIn('approved root MITNC-1.0 LICENSE', self.build(ok=False).stderr)
                path.write_bytes(original)

    def add_component(self, kind, evidence=True):
        path = self.materials / 'inventory.json'
        inventory = json.loads(path.read_text())
        component = dict(inventory[0], name='support-fixture', derivation='/nix/store/support.drv',
                         kind=kind, link_inputs=[])
        (self.materials / 'build/support.drv.json').write_text('{}\n')
        if kind == 'header':
            component['compile_inputs'] = ['/nix/store/header-root/include/header.h']
            if evidence:
                (self.materials / 'relink/header-dependencies.txt').write_text('/nix/store/header-root/include/header.h\n')
        if kind == 'linker-support':
            component.update(supporting_linker_or_conservative_dependency=True,
                             supporting_dependency_of=['/nix/store/support.drv'],
                             supporting_tool_inputs=['/nix/store/linker/bin/ld'])
            if evidence:
                (self.materials / 'relink/tools').mkdir(exist_ok=True)
                (self.materials / 'relink/tools/ld').write_text('synthetic linker tool')
        inventory.append(component)
        path.write_text(json.dumps(inventory))
        self.refresh_hashes()

    def test_header_only_requires_declared_kind_and_evidence(self):
        self.add_component('header', evidence=False)
        self.assertIn('compile-dependency evidence', self.build(ok=False).stderr)
        (self.materials / 'relink/header-dependencies.txt').write_text('/nix/store/header-root/include/header.h\n')
        self.refresh_hashes()
        self.build()

    def test_linker_support_requires_declared_kind_and_evidence(self):
        self.add_component('linker-support', evidence=False)
        self.assertIn('supporting-linker evidence', self.build(ok=False).stderr)
        (self.materials / 'relink/tools').mkdir()
        (self.materials / 'relink/tools/ld').write_text('synthetic linker tool')
        self.refresh_hashes()
        self.build()

    def test_linked_component_cannot_silently_have_no_link_inputs(self):
        self.add_component('linked')
        self.assertIn('linker-trace evidence', self.build(ok=False).stderr)

    def tui_release_fixture(self, capable=True):
        self.config.update(version='0.4.0', tui_name='seshui')
        self.save_config()
        self.run_tool('--generate')
        (self.materials / 'source/application/release.json').write_text(json.dumps(self.config))
        completion = 'printf "tui\\n"' if capable else ':'
        self.change_fixture_binary('#!/bin/sh\ncase "${1-}" in --version) printf "seshpeek 0.4.0\\n";; '
                                   '__complete) [ "${2-}" = tui ] || exit 4; ' + completion + ';; *) exit 4;; esac\n')

    def test_new_tui_identity_is_safe_and_distinct(self):
        for value in ('', 'seshpeek', 'bsess', '../seshui', "seshui'; execute"):
            with self.subTest(value=value):
                self.config['tui_name'] = value
                self.save_config()
                self.run_tool('--generate', ok=False)

    def test_declared_tui_release_requires_actual_binary_capability(self):
        self.tui_release_fixture(capable=False)
        self.assertIn('does not advertise the TUI completion capability', self.build(ok=False).stderr)
        self.assertFalse(self.output.exists())

    def test_tui_release_packages_new_version_and_installs_shared_alias(self):
        self.tui_release_fixture()
        self.build()
        self.assertEqual(json.loads((self.output / 'release.json').read_text())['tui_name'], 'seshui')
        prefix = self.base / 'tui-installed'
        result = subprocess.run(['/bin/sh', str(self.output / 'install.sh'), '--prefix', str(prefix),
                                 '--artifact-dir', str(self.output), '--path', 'none'], env=self.env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((prefix / 'bin/seshui').is_symlink())
        self.assertEqual((prefix / 'bin/seshui').stat().st_ino, (prefix / 'bin/seshpeek').stat().st_ino)
        self.assertEqual((prefix / 'share/seshpeek/v0.4.0/FEATURES').read_bytes(), b'tui=1\n')

    def test_schema1_without_tui_name_remains_supported(self):
        self.assertNotIn('tui_name', self.config)
        self.build()
        self.assertIn("TUI=''", (self.output / 'install.sh').read_text())


if __name__ == '__main__':
    unittest.main()

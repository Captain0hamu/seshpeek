#!/usr/bin/env python3
"""Synthetic installer lifecycle tests, simulating the supported release host.

The fixtures are shell scripts, not x86_64 product binaries. Private uname models
Linux x86_64 on every test runner; unsupported-target tests override that model.
No result here establishes actual native artifact support on the runner's CPU.
"""
import hashlib
import faulthandler
import json
import os
import re
import select
from pathlib import Path
import shutil
import shlex
import subprocess
import sys
import tempfile
import time
import unittest


ROOT = Path(__file__).resolve().parents[1]
TMP_DIR = '/tmp/opencode' if Path('/tmp/opencode').is_dir() else None


def render_installer_text():
    generated = os.environ.get('SESHPEEK_INSTALLER')
    text = Path(generated).read_text() if generated else (ROOT / 'install.sh.in').read_text()
    # Synthetic lifecycle identity is independent of the application version.
    if generated:
        for key, value in {'NAME': 'seshpeek', 'LEGACY': 'bsess', 'TUI': 'seshui',
                           'DEFAULT_VERSION': '0.3.0', 'REPOSITORY': 'Captain0hamu/seshpeek'}.items():
            text, count = re.subn(r'^' + key + r"='[^']*'$", key + "='" + value + "'", text, flags=re.M)
            if count != 1:
                raise AssertionError('Malformed generated installer field: ' + key)
    for key, value in {'NAME': 'seshpeek', 'LEGACY': 'bsess', 'TUI': 'seshui', 'VERSION': '0.3.0', 'REPOSITORY': 'Captain0hamu/seshpeek'}.items():
        text = text.replace('@' + key + '@', value)
    return text


def write_uname(tools):
    uname = tools / 'uname'
    uname.write_text('#!/bin/sh\ncase "$1" in -s) echo Linux;; -m) echo x86_64;; -r) echo 6.18.60;; *) exit 2;; esac\n')
    uname.chmod(0o700)


def write_assets(assets, version, tui=False):
    stem = f'seshpeek-{version}-linux-x86_64'
    binary = f'#!/bin/sh\nprintf "seshpeek {version}\\n"\n'
    if tui:
        binary = (f'#!/bin/sh\ncase "${{1-}}" in\n'
                  f'  __complete) [ "${{2-}}" = tui ] && printf "tui\\n"; exit 0;;\n'
                  f'  --version) printf "seshpeek {version}\\n"; exit 0;;\nesac\n'
                  f'case "${{0##*/}}" in seshui) printf "seshui synthetic {version}\\n";; *) printf "seshpeek {version}\\n";; esac\n')
    values = {stem: binary,
              stem + '.LICENSE': 'Synthetic MIT fixture\n',
              stem + '.THIRD_PARTY_NOTICES': 'Synthetic notices only\n'}
    for name, text in values.items():
        (assets / name).write_text(text)
    (assets / 'SHA256SUMS').write_text(''.join(
        hashlib.sha256(text.encode()).hexdigest() + '  ' + name + '\n' for name, text in values.items()))


class InstallerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._templates = {}
        cls._template_temp = None
        cls.addClassCleanup(cls._cleanup_templates)

    @classmethod
    def _cleanup_templates(cls):
        if cls._template_temp is not None:
            cls._template_temp.cleanup()
            cls._template_temp = None
        cls._templates = {}

    @classmethod
    def template_prefix(cls, state):
        cached = cls._templates.get(state)
        if cached is not None:
            return cached
        if cls._template_temp is None:
            cls._template_temp = tempfile.TemporaryDirectory(prefix='installer-templates-', dir=TMP_DIR)
        work = Path(tempfile.mkdtemp(prefix=state + '-', dir=cls._template_temp.name))
        assets = work / 'assets'
        assets.mkdir()
        tools = work / 'tools'
        tools.mkdir()
        write_uname(tools)
        script = work / 'install.sh'
        script.write_text(render_installer_text())
        env = dict(os.environ, HOME=str(work), SHELL='', XDG_CONFIG_HOME=str(work / '.config'),
                   PATH=str(tools) + os.pathsep + os.environ['PATH'])
        env.pop('ZDOTDIR', None)
        for key in ('FAULT_SCOPE', 'FAULT_ACTION', 'FAULT_NUMBER', 'FAULT_COUNTER'):
            env.pop(key, None)
        prefix = work / 'prefix with spaces'

        def run(*args):
            result = subprocess.run(['/bin/sh', str(script), '--prefix', str(prefix),
                                     '--artifact-dir', str(assets), *args],
                                    env=env, text=True, capture_output=True)
            if result.returncode != 0:
                raise AssertionError(f'Template {state} setup failed: {result.stderr}')

        if state == 'installed-0.3.0':
            write_assets(assets, '0.3.0')
            run()
        elif state == 'updated-0.3.1':
            write_assets(assets, '0.3.0')
            run()
            write_assets(assets, '0.3.1')
            run('--update', '--version', '0.3.1')
        elif state == 'installed-0.4.0-tui':
            write_assets(assets, '0.4.0', tui=True)
            run('--version', '0.4.0')
        elif state == 'updated-0.4.0-tui':
            write_assets(assets, '0.3.0')
            run()
            write_assets(assets, '0.4.0', tui=True)
            run('--update', '--version', '0.4.0')
        elif state == 'rolledback-0.4.0-tui':
            write_assets(assets, '0.3.0')
            run()
            write_assets(assets, '0.4.0', tui=True)
            run('--update', '--version', '0.4.0')
            run('--rollback')
        else:
            raise KeyError('Unknown template state: ' + state)
        template = Path(cls._template_temp.name) / (state + '-template')
        shutil.move(str(prefix), str(template))
        cls._templates[state] = template
        shutil.rmtree(work)
        return template

    def use_template(self, state):
        template = self.template_prefix(state)
        if self.prefix.is_symlink() or self.prefix.is_file():
            self.prefix.unlink()
        elif self.prefix.exists():
            shutil.rmtree(self.prefix)
        shutil.copytree(template, self.prefix, symlinks=True)

    def setUp(self):
        # Preserve the active test name and Python wait stack before CTest's
        # independent 600s deadline. This does not extend or suppress failures.
        faulthandler.dump_traceback_later(60, repeat=True)
        self.addCleanup(faulthandler.cancel_dump_traceback_later)
        self.install_step = 0
        self.temp = tempfile.TemporaryDirectory(prefix='installer-', dir=TMP_DIR)
        self.addCleanup(self.temp.cleanup)
        self.base = Path(self.temp.name)
        self.prefix = self.base / 'prefix with spaces'
        self.assets = self.base / 'assets'
        self.assets.mkdir()
        self.tools = self.base / 'tools'
        self.tools.mkdir()
        write_uname(self.tools)
        self.env = dict(os.environ, HOME=str(self.base), SHELL='', XDG_CONFIG_HOME=str(self.base / '.config'),
                        PATH=str(self.tools) + os.pathsep + os.environ['PATH'])
        self.env.pop('ZDOTDIR', None)
        self.script = self.base / 'install.sh'
        self.script.write_text(render_installer_text())
        self.assets_for('0.3.0')

    def assets_for(self, version, tui=False):
        write_assets(self.assets, version, tui)

    def run_install(self, *args, ok=True, local=True):
        command = ['/bin/sh', str(self.script), '--prefix', str(self.prefix)]
        if local:
            command += ['--artifact-dir', str(self.assets)]
        self.install_step += 1
        # Synthetic fixture metadata only; never emit captured child output.
        diagnostic = {'test': self.id(), 'step': self.install_step,
                      'fixture': self.prefix.name, 'args': args,
                      'fault': {key: self.env.get(key) for key in
                                ('FAULT_SCOPE', 'FAULT_ACTION', 'FAULT_NUMBER')}}
        print('installer begin ' + json.dumps(diagnostic, sort_keys=True), file=sys.stderr, flush=True)
        began = time.monotonic()
        result = subprocess.run(command + list(args), env=self.env, text=True, capture_output=True)
        print(f'installer end step={self.install_step} exit={result.returncode} '
              f'seconds={time.monotonic()-began:.3f}', file=sys.stderr, flush=True)
        if ok:
            self.assertEqual(result.returncode, 0, result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
        return result

    def executable(self):
        return subprocess.check_output([str(self.prefix / 'bin/seshpeek'), '--version'], text=True).strip()

    def assert_no_stage(self):
        root = self.prefix / 'share/seshpeek'
        self.assertFalse(list(root.glob('.stage.*')))
        lock = root / '.lock'
        if lock.exists():
            self.assertTrue(lock.is_file())
            self.assertEqual(lock.stat().st_size, 0)

    def test_install_update_rollback_uninstall(self):
        self.run_install()
        self.assertEqual(self.executable(), 'seshpeek 0.3.0')
        self.assertEqual(subprocess.check_output([str(self.prefix / 'bin/bsess')], text=True).strip(), 'seshpeek 0.3.0')
        self.run_install(ok=False)
        self.assets_for('0.3.1')
        self.run_install('--update', '--version', '0.3.1')
        self.assertEqual(self.executable(), 'seshpeek 0.3.1')
        self.run_install('--rollback')
        self.assertEqual(self.executable(), 'seshpeek 0.3.0')
        self.run_install('--rollback')
        self.assertEqual(self.executable(), 'seshpeek 0.3.1')
        self.assets_for('0.3.2')
        self.run_install('--update', '--version', '0.3.2')
        # Older verified generations stay retained until uninstall so journal
        # undo never depends on destructive, partially completed garbage collection.
        self.assertTrue((self.prefix / 'share/seshpeek/v0.3.0').exists())
        unrelated = self.prefix / 'bin/unrelated'
        unrelated.write_text('keep me')
        config = self.base / '.config/bsess/settings'
        config.parent.mkdir(parents=True)
        config.write_text('synthetic retained runtime configuration')
        self.run_install('--uninstall')
        self.assertEqual(unrelated.read_text(), 'keep me')
        self.assertTrue(config.exists())
        self.assertFalse((self.prefix / 'share/seshpeek').exists())

    def test_dry_run_no_writes_or_fetch(self):
        result = self.run_install('--dry-run', local=False)
        self.assertIn('v0.3.0/seshpeek-0.3.0-linux-x86_64', result.stdout)
        self.assertFalse(self.prefix.exists())

    def test_wrong_hash_cleanup_and_retry(self):
        (self.assets / 'seshpeek-0.3.0-linux-x86_64').write_text('corrupt')
        self.assertIn('Checksum mismatch', self.run_install(ok=False).stderr)
        self.assert_no_stage()
        self.assets_for('0.3.0')
        self.run_install()

    def test_failed_update_keeps_current(self):
        self.use_template('installed-0.3.0')
        self.assets_for('0.3.1')
        (self.assets / 'seshpeek-0.3.1-linux-x86_64.LICENSE').unlink()
        self.run_install('--update', '--version', '0.3.1', ok=False)
        self.assertEqual(self.executable(), 'seshpeek 0.3.0')
        self.assert_no_stage()

    def test_modified_owned_files_refused(self):
        self.use_template('installed-0.3.0')
        path = self.prefix / 'share/seshpeek/v0.3.0/LICENSE'
        path.write_text('user modified')
        for operation in ('--uninstall', '--rollback', '--update'):
            self.assertIn('Modified owned files', self.run_install(operation, ok=False).stderr)
        self.assertTrue(path.exists())
        self.assert_no_stage()

    def test_foreign_executables_never_overwritten(self):
        (self.prefix / 'bin').mkdir(parents=True)
        for alias in ('seshpeek', 'bsess'):
            path = self.prefix / 'bin' / alias
            path.write_text('foreign')
            self.run_install(ok=False)
            self.assertEqual(path.read_text(), 'foreign')
            path.unlink()

    def test_symlink_ancestors_refused(self):
        actual = self.base / 'actual'
        actual.mkdir()
        self.prefix.symlink_to(actual, target_is_directory=True)
        self.assertIn('Symlink path refused', self.run_install(ok=False).stderr)
        self.assertEqual(list(actual.iterdir()), [])

    def test_bin_directory_symlink_refused(self):
        self.prefix.mkdir()
        (self.prefix / 'bin').symlink_to(self.assets, target_is_directory=True)
        self.run_install(ok=False)

    def test_trailing_slash_symlink_refused(self):
        self.prefix.symlink_to(self.assets, target_is_directory=True)
        self.run_install('--prefix', str(self.prefix) + '/', ok=False)

    def test_dangling_foreign_symlink_refused(self):
        (self.prefix / 'bin').mkdir(parents=True)
        (self.prefix / 'bin/seshpeek').symlink_to('does-not-exist')
        self.run_install(ok=False)

    def test_world_writable_prefix_refused(self):
        self.prefix.mkdir(mode=0o777)
        self.prefix.chmod(0o777)
        self.assertIn('Writable untrusted', self.run_install(ok=False).stderr)

    def test_foreign_state_file_preserved(self):
        self.use_template('installed-0.3.0')
        foreign = self.prefix / 'share/seshpeek/v0.3.0/foreign'
        foreign.write_text('keep')
        self.run_install('--uninstall', ok=False)
        self.assertEqual(foreign.read_text(), 'keep')
        foreign.unlink()
        foreign = self.prefix / 'share/seshpeek/foreign'
        foreign.write_text('keep')
        self.run_install('--uninstall', ok=False)
        self.assertEqual(foreign.read_text(), 'keep')

    def test_changed_alias_refused(self):
        self.use_template('installed-0.3.0')
        alias = self.prefix / 'bin/bsess'
        alias.unlink()
        alias.symlink_to('foreign')
        self.run_install('--uninstall', ok=False)
        self.assertTrue((self.prefix / 'bin/seshpeek').exists())

    def test_local_symlink_asset_refused(self):
        binary = self.assets / 'seshpeek-0.3.0-linux-x86_64'
        target = self.assets / 'target'
        binary.rename(target)
        binary.symlink_to('target')
        self.run_install(ok=False)
        self.assert_no_stage()

    def test_hardlinked_owned_file_refused(self):
        self.use_template('installed-0.3.0')
        path = self.prefix / 'share/seshpeek/v0.3.0/LICENSE'
        os.link(path, self.base / 'hardlink')
        self.assertIn('Hardlinked', self.run_install('--uninstall', ok=False).stderr)

    def test_unsupported_architecture(self):
        stub = self.tools / 'uname'
        stub.write_text('#!/bin/sh\ncase "$1" in -s) echo Linux;; -r) echo 6.18.60;; *) echo aarch64;; esac\n')
        stub.chmod(0o755)
        self.assertIn('Unsupported target', self.run_install(ok=False).stderr)
        self.assertFalse(self.prefix.exists())

    def fake_kernel(self, version):
        stub = self.tools / 'uname'
        stub.write_text('#!/bin/sh\ncase "$1" in -s) echo Linux;; -m) echo x86_64;; -r) printf "%s\\n" '
                        + shlex.quote(version) + ';; *) exit 2;; esac\n')
        stub.chmod(0o755)

    def forbid_network(self):
        marker = self.base / 'unexpected-network'
        curl = self.tools / 'curl'
        curl.write_text('#!/bin/sh\nprintf unexpected > ' + shlex.quote(str(marker)) + '\nexit 77\n')
        curl.chmod(0o755)
        return marker

    def test_old_kernel_rejected_before_files_or_network(self):
        marker = self.forbid_network()
        for release in ('4.19.99', '5.2.99-custom', '3.17', '5.0.0'):
            with self.subTest(release=release):
                self.fake_kernel(release)
                self.assertIn('kernel >= 5.3', self.run_install(local=False, ok=False).stderr)
                self.assertFalse(self.prefix.exists())
                self.assertFalse(marker.exists())

    def test_unparseable_kernel_rejected_before_files_or_network(self):
        marker = self.forbid_network()
        for release in ('unknown', '5.x-custom', 'five.3', '5.3junk', '5.3.', '5.3-', '6.18\ncustom', '9' * 129 + '.1'):
            with self.subTest(release=release):
                self.fake_kernel(release)
                self.assertIn('Unparseable Linux kernel', self.run_install(local=False, ok=False).stderr)
                self.assertFalse(self.prefix.exists())
                self.assertFalse(marker.exists())

    def test_kernel_api_floor_and_newer_suffixes(self):
        for release in ('5.3', '5.3.0-custom', '6.18.60', '6.18.60+nixos', '7.0-rc1'):
            with self.subTest(release=release):
                self.fake_kernel(release)
                self.run_install('--dry-run', local=False)
                self.assertFalse(self.prefix.exists())

    def test_bad_versions_and_arguments(self):
        for value in ('latest', '../0.3.0', '1.2', '1.2.3.4', '1.2;touch bad', '1..2'):
            self.run_install('--version', value, ok=False)
        self.run_install('--prefix', ok=False)
        self.run_install('--update', '--rollback', ok=False)

    def test_manifest_not_executed(self):
        marker = self.base / 'executed'
        (self.assets / 'SHA256SUMS').write_text(f'$(touch {marker})  seshpeek-0.3.0-linux-x86_64\n')
        self.run_install(ok=False)
        self.assertFalse(marker.exists())

    def test_duplicate_checksum_refused(self):
        path = self.assets / 'SHA256SUMS'
        path.write_text(path.read_text() * 2)
        self.assertIn('duplicate', self.run_install(ok=False).stderr)

    def test_https_fixed_urls_and_curl_failure(self):
        stub = self.tools / 'curl'
        stub.write_text(f'#!{sys.executable}\n' + '''import json, os, pathlib, shutil, sys
args = sys.argv[1:]
with open(os.environ['CURL_LOG'], 'a') as out: out.write(json.dumps(args) + '\\n')
if os.environ.get('CURL_FAIL'): sys.exit(22)
name = args[-1].rsplit('/', 1)[-1]
shutil.copyfile(pathlib.Path(os.environ['ASSETS']) / name, args[args.index('--output') + 1])
''')
        stub.chmod(0o755)
        log = self.base / 'curl.jsonl'
        self.env.update(CURL_LOG=str(log), ASSETS=str(self.assets), CURL_FAIL='1')
        self.run_install(ok=False, local=False)
        self.assert_no_stage()
        del self.env['CURL_FAIL']
        self.run_install(local=False)
        for line in log.read_text().splitlines():
            args = json.loads(line)
            self.assertEqual(args[0], '--disable')
            self.assertEqual(args[args.index('--proto') + 1], '=https')
            self.assertEqual(args[args.index('--proto-redir') + 1], '=https')
            self.assertIn('--tlsv1.2', args)
            self.assertTrue(args[-1].startswith('https://github.com/Captain0hamu/seshpeek/releases/download/v0.3.0/'))

    def restricted_tools(self, omitted=()):
        for command in ('uname', 'id', 'stat', 'dirname', 'mkdir', 'rmdir', 'mktemp', 'mv', 'cp', 'chmod', 'ln', 'readlink', 'rm', 'cmp', 'cat', 'flock', 'grep', 'dd', 'timeout', 'sh', 'sha256sum', 'shasum'):
            location = shutil.which(command)
            if location and command not in omitted and not (self.tools / command).exists():
                (self.tools / command).symlink_to(location)
        self.env['PATH'] = str(self.tools)

    def test_missing_hash_dependencies(self):
        self.restricted_tools(('sha256sum', 'shasum'))
        self.assertIn('sha256sum or shasum', self.run_install(ok=False).stderr)
        self.assertFalse(self.prefix.exists())

    def test_shasum_fallback(self):
        if not shutil.which('shasum'):
            self.skipTest('shasum not available on host')
        self.restricted_tools(('sha256sum',))
        self.run_install()

    def test_missing_download_dependency(self):
        self.restricted_tools()
        self.assertIn('Missing dependency: curl', self.run_install(ok=False, local=False).stderr)
        self.assertFalse((self.prefix / 'bin/seshpeek').exists())

    def test_no_previous_rollback(self):
        self.use_template('installed-0.3.0')
        self.assertIn('No previous', self.run_install('--rollback', ok=False).stderr)
        self.assert_no_stage()

    def fault_wrappers(self):
        # Wrappers are test-only PATH tools. Production has no fault-injection
        # environment variables, command flags or download bypasses.
        for command in ('ln', 'mv', 'rm', 'rmdir'):
            real = shutil.which(command)
            stub = self.tools / command
            helper = self.tools / (command + '-fault.py')
            helper.write_text(f'#!{sys.executable}\nREAL={real!r}\nCOMMAND={command!r}\n' + '''import os, pathlib, signal, subprocess, sys
args = sys.argv[1:]
destination = pathlib.Path(args[-1]).name
relevant = ((COMMAND == 'mv' and destination in ('current', 'previous')) or
            (COMMAND == 'ln' and (destination == 'next' or destination in ('seshpeek', 'bsess', 'seshui'))))
if os.environ.get('FAULT_SCOPE') == 'generation':
    relevant = COMMAND == 'mv' and destination.startswith('v')
scope = os.environ.get('FAULT_SCOPE', '')
if scope == 'tui-alias': relevant = COMMAND in ('ln', 'rm') and destination == 'seshui'
if scope.startswith('uninstall-'):
    relevant = {
        'uninstall-publish': COMMAND == 'mv' and destination == '.retire',
        'uninstall-cutover': COMMAND == 'mv' and destination.startswith('.seshpeek-retired.'),
        'uninstall-alias': COMMAND == 'rm' and pathlib.Path(args[-1]).parent.name == 'bin',
        'uninstall-file': COMMAND == 'rm' and '.seshpeek-retired.' in args[-1],
        'uninstall-dir': COMMAND == 'rmdir' and '.seshpeek-retired.' in args[-1],
    }.get(scope, False)
active = os.environ.get('FAULT_NUMBER') and relevant
if active:
    counter = pathlib.Path(os.environ['FAULT_COUNTER'])
    number = int(counter.read_text()) + 1 if counter.exists() else 1
    counter.write_text(str(number))
    fire = number == int(os.environ['FAULT_NUMBER']) or (os.environ['FAULT_ACTION'] == 'persistent' and number >= int(os.environ['FAULT_NUMBER']))
else: fire = False
if fire and os.environ['FAULT_ACTION'] in ('fail', 'persistent'): sys.exit(73)
if fire and os.environ['FAULT_ACTION'] == 'kill-before':
    os.kill(os.getppid(), signal.SIGKILL)
    sys.exit(73)
result = subprocess.run([REAL] + args)
if fire and result.returncode == 0:
    os.kill(os.getppid(), signal.SIGTERM if os.environ['FAULT_ACTION'] == 'term' else signal.SIGKILL)
sys.exit(result.returncode)
''')
            stub.write_text('#!/bin/sh\n' + f'if [ -z "${{FAULT_NUMBER:-}}" ]; then exec {shlex.quote(real)} "$@"; fi\n'
                            + (f'case "${{FAULT_SCOPE:-}}" in uninstall-alias|uninstall-file|uninstall-dir|tui-alias) ;; *) exec {shlex.quote(real)} "$@";; esac\n' if command in ('rm', 'rmdir') else '')
                            + f'exec {shlex.quote(sys.executable)} {shlex.quote(str(helper))} "$@"\n')
            stub.chmod(0o755)

    def prepare_fault_case(self, operation, number):
        self.prefix = self.base / f'{operation}-{number}'
        if operation != 'install':
            self.use_template('updated-0.3.1')
        if operation == 'update':
            self.assets_for('0.3.2')
            return ('--update', '--version', '0.3.2')
        if operation == 'rollback':
            return ('--rollback',)
        return ()

    def exercise_faults(self, action):
        self.fault_wrappers()
        for operation in ('install', 'update', 'rollback'):
            for number in range(1, 5):
                with self.subTest(operation=operation, pointer_operation=number, action=action):
                    args = self.prepare_fault_case(operation, number)
                    counter = self.base / 'fault-counter'
                    counter.unlink(missing_ok=True)
                    self.env.update(FAULT_NUMBER=str(number), FAULT_COUNTER=str(counter), FAULT_ACTION=action)
                    self.run_install(*args, ok=False)
                    del self.env['FAULT_NUMBER']
                    if operation != 'install' and action != 'kill':
                        self.assertEqual(self.executable(), 'seshpeek 0.3.1')
                    root = self.prefix / 'share/seshpeek'
                    if action == 'kill' and number == 1:
                        self.assertTrue((root / '.transaction').is_dir())
                        before = {str(p.relative_to(root)): (p.lstat().st_mode, p.lstat().st_size, os.readlink(p) if p.is_symlink() else p.read_bytes() if p.is_file() else None)
                                  for p in root.rglob('*')}
                        self.run_install(*args, '--dry-run')
                        after = {str(p.relative_to(root)): (p.lstat().st_mode, p.lstat().st_size, os.readlink(p) if p.is_symlink() else p.read_bytes() if p.is_file() else None)
                                 for p in root.rglob('*')}
                        self.assertEqual(before, after)
                    elif action == 'kill':
                        self.assertTrue((root / '.transaction').is_dir())
                    self.run_install(*args)
                    self.assertFalse((root / '.transaction').exists())
                    self.assertEqual(self.executable(), 'seshpeek ' + {'install': '0.3.0', 'update': '0.3.2', 'rollback': '0.3.0'}[operation])
                    if operation != 'install':
                        self.run_install('--rollback')
                        self.assertEqual(self.executable(), 'seshpeek 0.3.1')
                    self.assert_no_stage()
                    if action == 'fail' and number == 1:
                        self.run_install('--uninstall')

    def test_pointer_failures_restore_and_retry(self):
        self.exercise_faults('fail')

    def test_pointer_sigterm_restores_and_retries(self):
        self.exercise_faults('term')

    def test_pointer_sigkill_recovers_on_next_call(self):
        self.exercise_faults('kill')

    def test_persistent_pointer_io_failure_keeps_recovery_journal(self):
        self.fault_wrappers()
        args = self.prepare_fault_case('update', 99)
        self.env.update(FAULT_NUMBER='4', FAULT_COUNTER=str(self.base / 'fault-counter'), FAULT_ACTION='persistent')
        self.run_install(*args, ok=False)
        self.assertTrue((self.prefix / 'share/seshpeek/.transaction').is_dir())
        self.assertEqual(self.executable(), 'seshpeek 0.3.1')
        del self.env['FAULT_NUMBER']
        self.run_install(*args)
        self.assertEqual(self.executable(), 'seshpeek 0.3.2')
        self.assert_no_stage()

    def test_recovery_itself_survives_second_sigkill(self):
        self.fault_wrappers()
        args = self.prepare_fault_case('update', 99)
        counter = self.base / 'fault-counter'
        self.env.update(FAULT_NUMBER='4', FAULT_COUNTER=str(counter), FAULT_ACTION='kill')
        self.run_install(*args, ok=False)
        counter.unlink()
        self.env['FAULT_NUMBER'] = '1'
        self.run_install(*args, ok=False)
        del self.env['FAULT_NUMBER']
        self.run_install(*args)
        self.assertEqual(self.executable(), 'seshpeek 0.3.2')
        self.assert_no_stage()
        self.run_install('--rollback')
        self.assertEqual(self.executable(), 'seshpeek 0.3.1')

    def test_generation_move_failure_or_signal_is_retryable(self):
        self.fault_wrappers()
        counter = self.base / 'fault-counter'
        for operation in ('install', 'update'):
            for action in ('fail', 'term', 'kill'):
                with self.subTest(operation=operation, action=action):
                    args = self.prepare_fault_case(operation, 'generation-' + action)
                    counter.unlink(missing_ok=True)
                    self.env.update(FAULT_NUMBER='1', FAULT_COUNTER=str(counter), FAULT_ACTION=action, FAULT_SCOPE='generation')
                    self.run_install(*args, ok=False)
                    del self.env['FAULT_NUMBER']
                    if operation == 'update':
                        self.assertEqual(self.executable(), 'seshpeek 0.3.1')
                    self.run_install(*args)
                    self.assertEqual(self.executable(), 'seshpeek ' + ('0.3.0' if operation == 'install' else '0.3.2'))
                    self.assert_no_stage()
                    if action == 'fail':
                        self.run_install('--uninstall')
                    del self.env['FAULT_SCOPE']

    def interrupted_install(self):
        self.fault_wrappers()
        self.env.update(FAULT_NUMBER='2', FAULT_COUNTER=str(self.base / 'fault-counter'), FAULT_ACTION='kill')
        self.run_install(ok=False)
        del self.env['FAULT_NUMBER']
        return self.prefix / 'share/seshpeek/.transaction'

    def test_journal_tampering_fails_closed(self):
        journal = self.interrupted_install()
        record = journal / 'RECORD'
        record.write_text(record.read_text().replace('v0.3.0', '../../foreign'))
        # Even a recomputed checksum cannot grant arbitrary path authority.
        (journal / 'SHA256').write_text(hashlib.sha256(record.read_bytes()).hexdigest() + '\n')
        current = os.readlink(self.prefix / 'share/seshpeek/current')
        self.assertIn('Invalid transaction version', self.run_install(ok=False).stderr)
        self.assertEqual(os.readlink(self.prefix / 'share/seshpeek/current'), current)
        self.assertTrue(journal.exists())

    def test_journal_oversize_symlink_hardlink_refused(self):
        journal = self.interrupted_install()
        record = journal / 'RECORD'
        original = record.read_bytes()
        record.write_bytes(b'x' * 1025)
        self.assertIn('Oversized', self.run_install(ok=False).stderr)
        record.write_bytes(original)
        target = self.base / 'journal-record'
        record.rename(target)
        record.symlink_to(target)
        self.assertIn('file type', self.run_install(ok=False).stderr)
        record.unlink()
        os.link(target, record)
        self.assertIn('ownership, links or mode', self.run_install(ok=False).stderr)
        record.unlink()
        record.write_bytes(original)
        record.chmod(0o600)
        self.run_install()

    def test_interrupted_foreign_alias_never_deleted(self):
        self.interrupted_install()
        alias = self.prefix / 'bin/seshpeek'
        alias.write_text('foreign file after interruption')
        self.run_install(ok=False)
        self.assertEqual(alias.read_text(), 'foreign file after interruption')

    def test_unverified_abandoned_stage_is_preserved(self):
        self.use_template('installed-0.3.0')
        abandoned = self.prefix / 'share/seshpeek/.stage.ABCDEFGH'
        abandoned.mkdir(mode=0o700)
        foreign = abandoned / 'user-file'
        foreign.write_text('do not delete')
        self.assets_for('0.3.1')
        self.run_install('--update', '--version', '0.3.1')
        self.run_install('--uninstall', ok=False)
        self.assertEqual(foreign.read_text(), 'do not delete')
        self.assertEqual(self.executable(), 'seshpeek 0.3.1')

    def test_uninstall_failure_term_and_kill_are_resumable(self):
        self.fault_wrappers()
        counter = self.base / 'fault-counter'
        for phase in ('publish', 'cutover', 'alias', 'file', 'dir'):
            for action in ('fail', 'term', 'kill'):
                with self.subTest(phase=phase, action=action):
                    self.prefix = self.base / ('uninstall-' + phase + '-' + action)
                    self.use_template('installed-0.3.0')
                    lock = self.prefix / 'share/.seshpeek-installer.lock'
                    inode = lock.stat().st_ino
                    counter.unlink(missing_ok=True)
                    self.env.update(FAULT_NUMBER='1', FAULT_COUNTER=str(counter), FAULT_ACTION=action, FAULT_SCOPE='uninstall-' + phase)
                    self.run_install('--uninstall', ok=False)
                    del self.env['FAULT_NUMBER']
                    self.run_install('--uninstall')
                    self.assertFalse((self.prefix / 'share/seshpeek').exists())
                    self.assertFalse((self.prefix / 'bin/seshpeek').is_symlink())
                    self.assertEqual(lock.stat().st_ino, inode)
                    self.run_install()
                    self.assertEqual(self.executable(), 'seshpeek 0.3.0')
                    self.assertEqual(lock.stat().st_ino, inode)
                    if phase == 'publish' and action == 'fail':
                        self.run_install('--uninstall')
                    del self.env['FAULT_SCOPE']

    def test_uninstall_cutover_serializes_new_installer_on_same_inode(self):
        self.use_template('installed-0.3.0')
        lock = self.prefix / 'share/.seshpeek-installer.lock'
        inode = lock.stat().st_ino
        ready = self.base / 'ready.fifo'
        release = self.base / 'release.fifo'
        os.mkfifo(ready)
        os.mkfifo(release)
        ready_fd = os.open(ready, os.O_RDONLY | os.O_NONBLOCK)
        release_fd = os.open(release, os.O_RDWR | os.O_NONBLOCK)
        self.addCleanup(os.close, ready_fd)
        self.addCleanup(os.close, release_fd)
        real_mv = shutil.which('mv')
        wrapper = self.tools / 'mv'
        wrapper.write_text(f'#!{sys.executable}\nREAL={real_mv!r}\n' + '''import os, pathlib, subprocess, sys
args = sys.argv[1:]
result = subprocess.run([REAL] + args)
if result.returncode == 0 and pathlib.Path(args[-1]).name.startswith('.seshpeek-retired.'):
    ready = os.open(os.environ['CUTOVER_READY'], os.O_WRONLY)
    os.write(ready, b'1')
    os.close(ready)
    release = os.open(os.environ['CUTOVER_RELEASE'], os.O_RDONLY)
    os.read(release, 1)
    os.close(release)
sys.exit(result.returncode)
''')
        wrapper.chmod(0o755)
        self.env.update(CUTOVER_READY=str(ready), CUTOVER_RELEASE=str(release))
        process = subprocess.Popen(['/bin/sh', str(self.script), '--prefix', str(self.prefix), '--uninstall'],
                                   env=self.env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            readable, _, _ = select.select([ready_fd], [], [], 30)
            self.assertTrue(readable, 'uninstall did not reach the synchronized cutover')
            self.assertEqual(os.read(ready_fd, 1), b'1')
            self.assertFalse((self.prefix / 'share/seshpeek').exists())
            self.assertEqual(lock.stat().st_ino, inode)
            # The canonical root is absent, but a second invocation must not
            # recreate it or acquire a different lock during the old EXIT path.
            blocked = self.run_install(ok=False)
            self.assertIn('Installation locked', blocked.stderr)
            self.assertFalse((self.prefix / 'share/seshpeek').exists())
            os.write(release_fd, b'1')
            stdout, stderr = process.communicate(timeout=30)
            self.assertEqual(process.returncode, 0, stderr + stdout)
        finally:
            if process.poll() is None:
                os.write(release_fd, b'1')
                process.kill()
                process.communicate(timeout=30)
        self.run_install()
        self.assertEqual(lock.stat().st_ino, inode)
        self.assertEqual(self.executable(), 'seshpeek 0.3.0')
        self.assertFalse((self.prefix / 'share/seshpeek/.transaction').exists())

    def test_uninstall_receipt_detects_modified_or_foreign_remaining_files(self):
        self.use_template('installed-0.3.0')
        self.fault_wrappers()
        self.env.update(FAULT_NUMBER='1', FAULT_COUNTER=str(self.base / 'fault-counter'),
                        FAULT_ACTION='kill', FAULT_SCOPE='uninstall-cutover')
        self.run_install('--uninstall', ok=False)
        del self.env['FAULT_NUMBER']
        retired = next((self.prefix / 'share').glob('.seshpeek-retired.*'))
        license_file = retired / 'v0.3.0/LICENSE'
        original = license_file.read_bytes()
        license_file.write_text('modified after retirement')
        self.assertIn('Modified retired file', self.run_install('--uninstall', ok=False).stderr)
        self.assertEqual(license_file.read_text(), 'modified after retirement')
        license_file.write_bytes(original)
        foreign = retired / 'foreign-file'
        foreign.write_text('must not be removed')
        self.run_install('--uninstall', ok=False)
        self.assertEqual(foreign.read_text(), 'must not be removed')
        foreign.unlink()
        self.run_install('--uninstall')
        self.run_install()

    def test_stable_lock_rejects_symlinks_and_hardlinks(self):
        share = self.prefix / 'share'
        share.mkdir(parents=True)
        target = self.base / 'foreign-lock'
        target.write_text('')
        target.chmod(0o600)
        lock = share / '.seshpeek-installer.lock'
        lock.symlink_to(target)
        self.run_install(ok=False)
        lock.unlink()
        os.link(target, lock)
        self.run_install(ok=False)
        self.assertFalse((share / 'seshpeek').exists())

    def test_prepublication_kill_preserves_draft_without_blocking_uninstall(self):
        self.use_template('installed-0.3.0')
        self.fault_wrappers()
        self.env.update(FAULT_NUMBER='1', FAULT_COUNTER=str(self.base / 'fault-counter'),
                        FAULT_ACTION='kill-before', FAULT_SCOPE='uninstall-publish')
        self.run_install('--uninstall', ok=False)
        del self.env['FAULT_NUMBER']
        draft = next((self.prefix / 'share').glob('.seshpeek-uninstall-draft.*'))
        original = {p.name: p.read_bytes() for p in draft.iterdir()}
        self.assertEqual(self.executable(), 'seshpeek 0.3.0')
        self.run_install('--uninstall')
        self.assertFalse((self.prefix / 'share/seshpeek').exists())
        self.assertEqual({p.name: p.read_bytes() for p in draft.iterdir()}, original)
        self.run_install()

    def test_empty_uninstall_reservation_is_preserved_without_blocking(self):
        self.use_template('installed-0.3.0')
        reservation = self.prefix / 'share/.seshpeek-retired.ABCDEFGH'
        reservation.mkdir(mode=0o700)
        self.run_install('--uninstall')
        self.assertEqual(list(reservation.iterdir()), [])
        self.run_install()

    def path_state(self, backend):
        return self.prefix / ('share/.seshpeek-path-' + backend)

    def shell_executable(self, backend):
        executable = os.environ.get('TEST_' + backend.upper()) or shutil.which(backend)
        if not executable:
            self.skipTest(backend + ' unavailable; set TEST_' + backend.upper() + ' to exercise the real shell')
        return executable

    def exercise_real_path_shell(self, backend):
        executable = self.shell_executable(backend)
        self.prefix = self.base / (backend + " prefix 'spaces [x]*")
        self.env['SHELL'] = '/synthetic/bin/' + backend
        self.env['ZDOTDIR'] = str(self.base / "zsh config 'quoted")
        self.env['XDG_CONFIG_HOME'] = str(self.base / "fish config 'quoted")
        result = self.run_install()
        self.assertIn('cannot change its parent shell', result.stdout)
        state = self.path_state(backend)
        rc1 = Path((state / 'RC1').read_text().strip())
        rc2 = (state / 'RC2').read_text().strip()
        before = rc1.read_bytes()
        self.run_install('--update')
        self.assertEqual(rc1.read_bytes(), before)
        if backend == 'bash':
            command = [executable, '--noprofile', '--rcfile', str(rc1), '-ic', 'command -v seshpeek']
        else:
            command = [executable, '-ic', 'command -v seshpeek']
        process = subprocess.run(command, env=self.env, text=True, capture_output=True, timeout=20)
        self.assertEqual(process.returncode, 0, process.stderr)
        self.assertIn(str(self.prefix / 'bin/seshpeek'), process.stdout.splitlines())
        snippet = shlex.quote(str(state / 'SNIPPET'))
        if backend == 'fish':
            code = f"source {snippet}; source {snippet}; printf '%s\\n' $PATH"
        else:
            code = f". {snippet}; . {snippet}; printf '%s\\n' \"$PATH\""
        process = subprocess.run([executable, '-c', code], env=self.env, text=True, capture_output=True, timeout=20)
        self.assertEqual(process.returncode, 0, process.stderr)
        entries = process.stdout.splitlines() if backend == 'fish' else process.stdout.strip().split(':')
        self.assertEqual(entries.count(str(self.prefix / 'bin')), 1)
        self.assertIn(str(self.tools), entries)
        self.run_install('--uninstall')
        self.assertEqual(rc1.read_bytes(), b'')
        if rc2 != '-':
            self.assertEqual(Path(rc2).read_bytes(), b'')
        self.assertFalse((state / 'SNIPPET').exists())
        self.run_install()
        self.assertEqual(rc1.read_bytes(), before)

    def test_real_bash_startup_path_and_single_quote_prefix(self):
        self.exercise_real_path_shell('bash')

    def test_real_zsh_startup_path_and_single_quote_prefix(self):
        self.exercise_real_path_shell('zsh')

    def test_real_fish_startup_path_and_single_quote_prefix(self):
        self.exercise_real_path_shell('fish')

    def test_path_preserves_original_bytes_permissions_and_appended_edits(self):
        self.env['SHELL'] = '/bin/bash'
        rc = self.base / '.bashrc'
        original = b'# foreign block\n# existing byte: \xff\nexport USER_SETTING=1\n'
        rc.write_bytes(original)
        rc.chmod(0o640)
        group = rc.stat().st_gid
        attribute = False
        try:
            os.setxattr(rc, b'user.seshpeek_fixture', b'preserve-me')
            attribute = True
        except (AttributeError, OSError):
            pass
        profile = self.base / '.bash_login'
        profile.write_text('# selected login profile\n')
        self.run_install()
        self.assertEqual(rc.stat().st_mode & 0o777, 0o640)
        self.assertEqual(rc.stat().st_gid, group)
        if attribute:
            self.assertEqual(os.getxattr(rc, b'user.seshpeek_fixture'), b'preserve-me')
        self.assertEqual((self.path_state('bash') / 'RC2').read_text().strip(), str(profile))
        self.assertFalse((self.base / '.profile').exists())
        tail = b'export USER_APPENDED=2\n'
        with rc.open('ab') as stream:
            stream.write(tail)
        self.run_install('--uninstall')
        self.assertEqual(rc.read_bytes(), original + tail)
        self.assertEqual(profile.read_text(), '# selected login profile\n')
        self.assertEqual(rc.stat().st_mode & 0o777, 0o640)
        self.assertEqual(rc.stat().st_gid, group)
        if attribute:
            self.assertEqual(os.getxattr(rc, b'user.seshpeek_fixture'), b'preserve-me')

    def test_path_removal_preserves_unterminated_line_and_user_separator(self):
        self.env['SHELL'] = '/bin/bash'
        rc = self.base / '.bashrc'
        original = b'export USER_SETTING=1'
        rc.write_bytes(original)
        self.run_install()
        self.run_install('--uninstall')
        self.assertEqual(rc.read_bytes(), original)
        self.run_install()
        with rc.open('ab') as stream:
            stream.write(b'export USER_APPENDED=2\n')
        self.run_install('--uninstall')
        self.assertEqual(rc.read_bytes(), original + b'\nexport USER_APPENDED=2\n')

    def test_path_none_print_and_dry_run_do_not_edit_startup_files(self):
        self.env['SHELL'] = '/bin/bash'
        rc = self.base / '.bashrc'
        rc.write_text('# untouched startup\n')
        self.run_install('--dry-run')
        self.assertFalse(self.prefix.exists())
        for mode in ('none', 'print'):
            self.run_install('--path', mode)
            self.assertEqual(rc.read_text(), '# untouched startup\n')
            self.assertFalse(self.path_state('bash').exists())
            self.run_install('--uninstall', '--path', mode)
        self.assertFalse((self.base / '.profile').exists())

    def test_unsupported_shell_is_manual_and_override_is_explicit(self):
        self.env['SHELL'] = '/bin/unsupported-shell'
        self.assertIn('SHELL is unsupported or unset', self.run_install().stdout)
        self.assertFalse((self.base / '.bashrc').exists())
        self.run_install('--update', '--shell', 'bash')
        self.assertTrue((self.base / '.bashrc').exists())
        self.run_install('--path', 'bad', ok=False)
        self.run_install('--shell', 'sh', ok=False)

    def test_unsafe_shell_startup_files_are_refused_before_install(self):
        self.env['SHELL'] = '/bin/bash'
        rc = self.base / '.bashrc'
        foreign = self.base / 'foreign-startup'
        foreign.write_text('# do not overwrite\n')
        rc.symlink_to(foreign)
        self.run_install(ok=False)
        rc.unlink()
        os.link(foreign, rc)
        self.run_install(ok=False)
        rc.unlink()
        rc.mkdir()
        self.run_install(ok=False)
        rc.rmdir()
        rc.write_text('# writable unsafe\n')
        rc.chmod(0o666)
        self.run_install(ok=False)
        rc.chmod(0o400)
        self.run_install(ok=False)
        rc.chmod(0o2640)
        self.assertIn('Special-mode shell startup file', self.run_install(ok=False).stderr)
        self.assertFalse(self.prefix.exists())
        self.assertEqual(foreign.read_text(), '# do not overwrite\n')
        # Home Manager's symlinked rc is intentionally a manual/print case.
        rc.unlink()
        rc.symlink_to(foreign)
        self.run_install('--path', 'print')
        self.assertTrue(rc.is_symlink())

    def test_modified_owned_path_block_is_preserved_on_uninstall(self):
        self.env['SHELL'] = '/bin/bash'
        self.run_install()
        rc = self.base / '.bashrc'
        rc.write_text(rc.read_text().replace('then . ', 'then : user_changed; . '))
        changed = rc.read_bytes()
        snippet = self.path_state('bash') / 'SNIPPET'
        self.run_install('--update', ok=False)
        result = self.run_install('--uninstall')
        self.assertIn('PATH cleanup refused', result.stderr)
        self.assertEqual(rc.read_bytes(), changed)
        self.assertTrue(snippet.exists())

    def test_modified_snippet_and_unowned_marker_are_not_overwritten(self):
        self.env['SHELL'] = '/bin/bash'
        rc = self.base / '.bashrc'
        marker_id = hashlib.sha256((str(self.prefix) + '\n').encode()).hexdigest()
        rc.write_text(f'# >>> seshpeek PATH {marker_id} >>>\nforeign content\n')
        self.run_install(ok=False)
        self.assertIn('foreign content', rc.read_text())
        rc.write_text('# original\n')
        self.run_install()
        snippet = self.path_state('bash') / 'SNIPPET'
        snippet.write_text('# user-modified snippet\n')
        self.run_install('--uninstall')
        self.assertEqual(snippet.read_text(), '# user-modified snippet\n')
        self.assertIn('# >>> seshpeek PATH', rc.read_text())

    def test_path_detects_rc_change_during_download_then_repairs_on_update(self):
        self.env['SHELL'] = '/bin/bash'
        rc = self.base / '.bashrc'
        rc.write_text('# before\n')
        real_cp = shutil.which('cp')
        wrapper = self.tools / 'cp'
        wrapper.write_text(f'#!{sys.executable}\nREAL={real_cp!r}\nRC={str(rc)!r}\n' + '''import pathlib, subprocess, sys
args = sys.argv[1:]
result = subprocess.run([REAL] + args)
if pathlib.Path(args[0]).name == 'SHA256SUMS':
    with open(RC, 'a') as out: out.write('# concurrent user edit\\n')
sys.exit(result.returncode)
''')
        wrapper.chmod(0o755)
        self.assertIn('changed during installation', self.run_install(ok=False).stderr)
        self.assertEqual(rc.read_text(), '# before\n# concurrent user edit\n')
        self.assertEqual(self.executable(), 'seshpeek 0.3.0')
        wrapper.unlink()
        self.run_install('--update')
        self.assertTrue(rc.read_text().startswith('# before\n# concurrent user edit\n'))

    def test_rollback_and_path_none_uninstall_do_not_edit_startup(self):
        self.env['SHELL'] = '/bin/bash'
        self.run_install()
        rc = self.base / '.bashrc'
        self.assets_for('0.3.1')
        self.run_install('--update', '--version', '0.3.1')
        original = rc.read_bytes()
        self.run_install('--rollback')
        self.assertEqual(rc.read_bytes(), original)
        self.run_install('--uninstall', '--path', 'none')
        self.assertEqual(rc.read_bytes(), original)
        self.run_install('--uninstall')
        self.assertEqual(rc.read_bytes(), b'')

    def test_default_local_bin_prefix_and_both_aliases(self):
        self.env['SHELL'] = '/bin/bash'
        self.prefix = self.base / '.local'
        result = subprocess.run(['/bin/sh', str(self.script), '--artifact-dir', str(self.assets)],
                                env=self.env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.prefix / 'bin/seshpeek').exists())
        self.assertTrue((self.prefix / 'bin/bsess').exists())
        self.assertIn(str(self.prefix / 'bin'), (self.path_state('bash') / 'SNIPPET').read_text())

    def test_foreign_prefix_path_blocks_survive_owned_uninstall(self):
        self.env['SHELL'] = '/bin/bash'
        first_prefix = self.prefix
        self.run_install()
        second_prefix = self.base / 'second prefix'
        self.prefix = second_prefix
        self.run_install()
        second_block = (self.path_state('bash') / 'BLOCK').read_bytes()
        self.prefix = first_prefix
        self.run_install('--uninstall')
        self.assertEqual((self.base / '.bashrc').read_bytes(), second_block)
        self.prefix = second_prefix
        self.assertTrue((self.path_state('bash') / 'SNIPPET').exists())

    def test_attribute_copy_truncation_cannot_destroy_reconstructed_rc_data(self):
        self.env['SHELL'] = '/bin/bash'
        rc = self.base / '.bashrc'
        profile = self.base / '.bash_login'
        originals = {rc: b'export USER_SETTING=1', profile: b'# selected login profile\n'}
        for path, content in originals.items():
            path.write_bytes(content)
        real_cp = shutil.which('cp')
        log = self.base / 'attribute-copy.jsonl'
        wrapper = self.tools / 'cp'
        wrapper.write_text(f'#!{sys.executable}\nREAL={real_cp!r}\nLOG={str(log)!r}\n' + '''import json, pathlib, subprocess, sys
args = sys.argv[1:]
if '--attributes-only' in args:
    target = pathlib.Path(args[-1])
    with open(LOG, 'a') as out: out.write(json.dumps({'before_size': target.stat().st_size}) + '\\n')
    target.write_bytes(b'')
sys.exit(subprocess.run([REAL] + args).returncode)
''')
        wrapper.chmod(0o700)
        self.run_install()
        for path, content in originals.items():
            self.assertTrue(path.read_bytes().startswith(content))
        self.run_install('--uninstall')
        for path, content in originals.items():
            self.assertEqual(path.read_bytes(), content)
        observations = [json.loads(line) for line in log.read_text().splitlines()]
        self.assertEqual(len(observations), 4)
        self.assertTrue(all(event['before_size'] == 0 for event in observations))

    def test_empty_suffix_dd_append_never_truncates_user_prefix(self):
        self.env['SHELL'] = '/bin/bash'
        rc = self.base / '.bashrc'
        profile = self.base / '.bash_login'
        originals = {rc: b'export USER_SETTING=1', profile: b'# selected login profile\n'}
        for path, content in originals.items():
            path.write_bytes(content)
        real_dd = shutil.which('dd')
        log = self.base / 'eof-appends.jsonl'
        wrapper = self.tools / 'dd'
        wrapper.write_text(f'#!{sys.executable}\nREAL={real_dd!r}\nLOG={str(log)!r}\n' + '''import json, os, pathlib, stat, subprocess, sys
args = sys.argv[1:]
options = dict(arg.split('=', 1) for arg in args if '=' in arg)
source = pathlib.Path(options['if'])
if ('skip_bytes' in options.get('iflag', '') and 'count' not in options
        and int(options.get('skip', '0')) >= source.stat().st_size
        and stat.S_ISREG(os.fstat(1).st_mode)):
    notrunc = 'notrunc' in options.get('conv', '').split(',')
    with open(LOG, 'a') as out: out.write(json.dumps({'notrunc': notrunc}) + '\\n')
    # Deterministically model the uutils dd 0.10.0 EOF/O_APPEND truncation.
    if not notrunc: os.ftruncate(1, 0)
sys.exit(subprocess.run([REAL] + args).returncode)
''')
        wrapper.chmod(0o700)
        self.run_install()
        self.run_install('--uninstall')
        for path, content in originals.items():
            self.assertEqual(path.read_bytes(), content)
        observations = [json.loads(line) for line in log.read_text().splitlines()]
        self.assertEqual(len(observations), 2)
        self.assertTrue(all(event['notrunc'] for event in observations))

    def test_reconstructed_rc_content_is_verified_before_atomic_publish(self):
        self.env['SHELL'] = '/bin/bash'
        rc = self.base / '.bashrc'
        original = b'# preserve original startup file\n'
        rc.write_bytes(original)
        self.run_install()
        before_uninstall = rc.read_bytes()
        real_dd = shutil.which('dd')
        wrapper = self.tools / 'dd'
        wrapper.write_text(f'#!{sys.executable}\nREAL={real_dd!r}\n' + '''import os, stat, subprocess, sys
args = sys.argv[1:]
result = subprocess.run([REAL] + args)
if stat.S_ISREG(os.fstat(1).st_mode): os.write(1, b'injected corrupted copy')
sys.exit(result.returncode)
''')
        wrapper.chmod(0o700)
        result = self.run_install('--uninstall')
        self.assertIn('failed size/hash verification', result.stderr)
        self.assertEqual(rc.read_bytes(), before_uninstall)
        wrapper.unlink()
        self.run_install('--uninstall')
        self.assertEqual(rc.read_bytes(), original)

    def test_grep_capability_is_checked_before_any_install_mutation(self):
        self.env['SHELL'] = '/bin/bash'
        rc = self.base / '.bashrc'
        original = b'# must remain untouched\n'
        rc.write_bytes(original)
        real_grep = shutil.which('grep')
        wrapper = self.tools / 'grep'
        wrapper.write_text(f'#!{sys.executable}\nREAL={real_grep!r}\n' + '''import subprocess, sys
args = sys.argv[1:]
if '-b' in args:
    print('test grep: unrecognized option -b', file=sys.stderr)
    sys.exit(2)
sys.exit(subprocess.run([REAL] + args).returncode)
''')
        wrapper.chmod(0o700)
        result = self.run_install(ok=False)
        self.assertIn('Missing required grep byte-offset capability', result.stderr)
        self.assertFalse(self.prefix.exists())
        self.assertFalse((self.base / '.profile').exists())
        self.assertEqual(rc.read_bytes(), original)

    def test_private_uname_fixture_simulates_only_the_supported_release_host(self):
        for flag, expected in (('-s', 'Linux'), ('-m', 'x86_64'), ('-r', '6.18.60')):
            self.assertEqual(subprocess.check_output(['uname', flag], env=self.env, text=True).strip(), expected)

    def test_tui_alias_tracks_verified_capability_across_versions_and_rollback(self):
        self.use_template('installed-0.3.0')
        ui = self.prefix / 'bin/seshui'
        self.assertFalse(ui.is_symlink())
        self.assertEqual((self.prefix / 'share/seshpeek/v0.3.0/FEATURES').read_bytes(), b'tui=0\n')
        self.assets_for('0.4.0', tui=True)
        self.run_install('--update', '--version', '0.4.0')
        self.assertEqual(subprocess.check_output([str(ui)], text=True).strip(), 'seshui synthetic 0.4.0')
        self.assertEqual(ui.stat().st_ino, (self.prefix / 'bin/seshpeek').stat().st_ino)
        self.assertEqual((self.prefix / 'share/seshpeek/v0.4.0/FEATURES').read_bytes(), b'tui=1\n')
        self.run_install('--rollback')
        self.assertEqual(self.executable(), 'seshpeek 0.3.0')
        self.assertFalse(ui.is_symlink())
        self.run_install('--rollback')
        self.assertTrue(ui.is_symlink())
        self.assets_for('0.5.0', tui=False)
        self.run_install('--update', '--version', '0.5.0')
        self.assertFalse(ui.is_symlink(), 'version alone must not imply TUI support')
        self.run_install('--rollback')
        self.assertTrue(ui.is_symlink())
        self.run_install('--uninstall')
        self.assertFalse(ui.is_symlink())

    def legacy_generation(self):
        root = self.prefix / 'share/seshpeek'
        gen = root / 'v0.3.0'
        gen.mkdir(mode=0o700, parents=True)
        root.chmod(0o700)
        for filename, source in [('seshpeek', 'seshpeek-0.3.0-linux-x86_64'),
                                 ('LICENSE', 'seshpeek-0.3.0-linux-x86_64.LICENSE'),
                                 ('THIRD_PARTY_NOTICES', 'seshpeek-0.3.0-linux-x86_64.THIRD_PARTY_NOTICES')]:
            shutil.copyfile(self.assets / source, gen / filename)
        (gen / 'seshpeek').chmod(0o755)
        (gen / 'VERSION').write_text('0.3.0\n')
        (gen / 'MANIFEST').write_text(''.join(hashlib.sha256((gen / name).read_bytes()).hexdigest() + '  ' + name + '\n'
                                           for name in ('seshpeek', 'LICENSE', 'THIRD_PARTY_NOTICES', 'VERSION')))
        (root / 'current').symlink_to('v0.3.0')
        (self.prefix / 'bin').mkdir()
        for name in ('seshpeek', 'bsess'):
            (self.prefix / 'bin' / name).symlink_to('../share/seshpeek/current/seshpeek')
        return gen

    def test_pre_features_generations_remain_non_tui_and_rollback_compatible(self):
        gen = self.legacy_generation()
        original_manifest = (gen / 'MANIFEST').read_bytes()
        self.assets_for('0.4.0', tui=True)
        self.run_install('--update', '--version', '0.4.0')
        self.assertTrue((self.prefix / 'bin/seshui').is_symlink())
        self.run_install('--rollback')
        self.assertFalse((self.prefix / 'bin/seshui').is_symlink())
        self.assertFalse((gen / 'FEATURES').exists())
        self.assertEqual((gen / 'MANIFEST').read_bytes(), original_manifest)
        self.run_install('--uninstall')

    def test_foreign_tui_entry_is_never_adopted_overwritten_or_unlinked(self):
        self.use_template('installed-0.3.0')
        ui = self.prefix / 'bin/seshui'
        ui.write_text('foreign TUI program')
        self.assets_for('0.4.0', tui=True)
        self.assertIn('foreign TUI', self.run_install('--update', '--version', '0.4.0', ok=False).stderr)
        self.assertEqual(self.executable(), 'seshpeek 0.3.0')
        self.run_install('--uninstall')
        self.assertEqual(ui.read_text(), 'foreign TUI program')
        ui.unlink()
        ui.symlink_to('foreign-missing-target')
        self.run_install('--version', '0.4.0', ok=False)
        self.assertEqual(os.readlink(ui), 'foreign-missing-target')

    def prepare_tui_fault(self, operation, action):
        self.prefix = self.base / (operation + '-' + action)
        if operation == 'install':
            self.assets_for('0.4.0', tui=True)
            return ('--version', '0.4.0'), True, False
        state = {
            'upgrade': 'installed-0.3.0',
            'rollback-old': 'updated-0.4.0-tui',
            'rollback-new': 'rolledback-0.4.0-tui',
            'update-no-tui': 'updated-0.4.0-tui',
        }[operation]
        self.use_template(state)
        if operation == 'upgrade':
            self.assets_for('0.4.0', tui=True)
            return ('--update', '--version', '0.4.0'), True, False
        if operation.startswith('rollback'):
            return ('--rollback',), operation == 'rollback-new', operation == 'rollback-old'
        self.assets_for('0.5.0')
        return ('--update', '--version', '0.5.0'), False, True

    def test_tui_alias_failures_term_and_kill_recover_two_to_three_transitions(self):
        self.fault_wrappers()
        counter = self.base / 'tui-counter'
        for operation in ('install', 'upgrade', 'rollback-old', 'rollback-new', 'update-no-tui'):
            for action in ('fail', 'term', 'kill'):
                with self.subTest(operation=operation, action=action):
                    args, desired, old = self.prepare_tui_fault(operation, action)
                    counter.unlink(missing_ok=True)
                    self.env.update(FAULT_NUMBER='1', FAULT_COUNTER=str(counter), FAULT_ACTION=action, FAULT_SCOPE='tui-alias')
                    self.run_install(*args, ok=False)
                    del self.env['FAULT_NUMBER']
                    ui = self.prefix / 'bin/seshui'
                    if action != 'kill':
                        self.assertEqual(ui.is_symlink(), old)
                    else:
                        pointer = os.readlink(ui) if ui.is_symlink() else None
                        if operation in ('install', 'rollback-new'):
                            self.run_install(*args, '--dry-run')
                            self.assertEqual(os.readlink(ui) if ui.is_symlink() else None, pointer)
                    self.run_install(*args)
                    self.assertEqual(ui.is_symlink(), desired)
                    self.assert_no_stage()
                    if action == 'fail':
                        self.run_install('--uninstall')
                        self.assertFalse(ui.is_symlink())
                    del self.env['FAULT_SCOPE']

    def test_tui_retirement_receipt_survives_deleted_feature_files(self):
        self.use_template('installed-0.4.0-tui')
        self.fault_wrappers()
        self.env.update(FAULT_NUMBER='1', FAULT_COUNTER=str(self.base / 'tui-counter'),
                        FAULT_ACTION='kill', FAULT_SCOPE='uninstall-dir')
        self.run_install('--uninstall', ok=False)
        del self.env['FAULT_NUMBER']
        self.run_install('--uninstall')
        self.assertFalse((self.prefix / 'bin/seshui').is_symlink())

    def test_features_are_bounded_owned_boolean_metadata_not_shell(self):
        self.use_template('installed-0.3.0')
        features = self.prefix / 'share/seshpeek/v0.3.0/FEATURES'
        original = features.read_bytes()
        for value in (b'tui=1\n', b'tui=2\n', b'x' * 1024):
            features.write_bytes(value)
            self.run_install('--uninstall', ok=False)
        features.write_bytes(original)
        target = self.base / 'foreign-features'
        features.rename(target)
        features.symlink_to(target)
        self.run_install('--uninstall', ok=False)
        features.unlink()
        os.link(target, features)
        self.run_install('--uninstall', ok=False)
        self.assertTrue((self.prefix / 'bin/seshpeek').exists())

    def replace_binary_asset(self, version, text):
        name = 'seshpeek-' + version + '-linux-x86_64'
        (self.assets / name).write_text(text)
        manifest = self.assets / 'SHA256SUMS'
        lines = []
        for line in manifest.read_text().splitlines():
            checksum, filename = line.split('  ', 1)
            if filename == name:
                checksum = hashlib.sha256((self.assets / name).read_bytes()).hexdigest()
            lines.append(checksum + '  ' + filename)
        manifest.write_text('\n'.join(lines) + '\n')

    def test_tui_probe_is_bounded_and_dry_run_never_executes_artifact(self):
        self.use_template('installed-0.3.0')
        self.assets_for('0.4.0', tui=True)
        marker = self.base / 'probe-executed'
        binary = '#!/bin/sh\nif [ "${1-}" = __complete ]; then printf probe > ' + shlex.quote(str(marker)) + '; exec sleep 20; fi\nprintf "seshpeek 0.4.0\\n"\n'
        self.replace_binary_asset('0.4.0', binary)
        self.run_install('--update', '--version', '0.4.0', '--dry-run')
        self.assertFalse(marker.exists())
        result = self.run_install('--update', '--version', '0.4.0', ok=False)
        self.assertIn('probe failed or timed out', result.stderr)
        self.assertTrue(marker.exists())
        self.assertEqual(self.executable(), 'seshpeek 0.3.0')
        self.assertFalse((self.prefix / 'bin/seshui').is_symlink())
        self.assert_no_stage()

    def test_tui_probe_never_runs_before_download_hash_verification(self):
        self.assets_for('0.4.0', tui=True)
        marker = self.base / 'unverified-probe'
        (self.assets / 'seshpeek-0.4.0-linux-x86_64').write_text('#!/bin/sh\nprintf unsafe > ' + shlex.quote(str(marker)) + '\n')
        self.run_install('--version', '0.4.0', ok=False)
        self.assertFalse(marker.exists())

    def test_foreign_tui_after_interruption_fails_closed_without_unlink(self):
        self.use_template('installed-0.3.0')
        self.assets_for('0.4.0', tui=True)
        self.fault_wrappers()
        self.env.update(FAULT_NUMBER='1', FAULT_COUNTER=str(self.base / 'tui-counter'),
                        FAULT_ACTION='kill', FAULT_SCOPE='tui-alias')
        self.run_install('--update', '--version', '0.4.0', ok=False)
        del self.env['FAULT_NUMBER']
        ui = self.prefix / 'bin/seshui'
        ui.unlink()
        ui.write_text('foreign after interrupted install')
        self.run_install('--update', '--version', '0.4.0', ok=False)
        self.assertEqual(ui.read_text(), 'foreign after interrupted install')
        self.assertTrue((self.prefix / 'share/seshpeek/.transaction').exists())
        ui.unlink()
        self.run_install('--update', '--version', '0.4.0')
        self.assertTrue(ui.is_symlink())

    def test_tui_probe_output_limit_is_enforced(self):
        self.assets_for('0.4.0', tui=True)
        self.replace_binary_asset('0.4.0', '#!/bin/sh\nprintf "%05000d" 0\n')
        result = self.run_install('--version', '0.4.0', ok=False)
        self.assertIn('TUI capability probe', result.stderr)
        self.assertFalse((self.prefix / 'bin/seshui').is_symlink())
        self.assert_no_stage()


def run_shard():
    shards = int(os.environ.get('BSESS_INSTALLER_SHARDS', '1') or '1')
    if shards <= 1:
        return None
    shard = int(os.environ.get('BSESS_INSTALLER_SHARD', '0') or '0')
    if not 0 <= shard < shards:
        raise SystemExit(f'BSESS_INSTALLER_SHARD must be in 0..{shards - 1}')
    names = sorted(name for name in dir(InstallerTests)
                   if name.startswith('test_') and callable(getattr(InstallerTests, name)))
    suite = unittest.TestSuite(InstallerTests(name) for name in names[shard::shards])
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == '__main__':
    status = run_shard()
    if status is None:
        unittest.main(verbosity=2)
    else:
        sys.exit(status)

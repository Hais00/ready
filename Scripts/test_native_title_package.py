#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The renderer for a title's own process in the package: its sources, its three products and their signatures.
No compiler for the renderer, no engine and no real app: small stand-ins in a temporary folder."""
from contextlib import redirect_stdout
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import types
import unittest

sys.dont_write_bytecode = True
import build_ready
import package_frontend
import sign_ready

ROOT = package_frontend.ROOT


def program(path, text='int main(void){return 0;}', *options):
    path.parent.mkdir(parents=True, exist_ok=True)
    source = path.with_suffix('.source.c')
    source.write_text(text)
    subprocess.run(['clang', '-arch', 'arm64', '-Wl,-no_adhoc_codesign', *options, source, '-o', path], check=True)
    source.unlink()
    return path


def signed(path, *extra):
    return subprocess.run(['/usr/bin/codesign', '--verify', '--strict', *extra, path], capture_output=True).returncode == 0


class Folder(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix='ready-title-package-')
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()


class Signing(Folder):
    def app(self, parts=sign_ready.IN_PROCESS):
        app = self.root / 'Ready.app'
        contents = app / 'Contents'
        tools = contents / 'Resources/ReadySupport/StoreTools'
        tools.mkdir(parents=True)
        (tools / 'runtime.json').write_text('{}')
        (contents / 'Info.plist').write_text('<?xml version="1.0"?><plist version="1.0"><dict><key>CFBundleExecutable</key><string>ready</string>'
                                             '<key>CFBundleIdentifier</key><string>test.ready</string></dict></plist>')
        for name in ('ready', 'ReadySensorsHelper'):
            program(contents / 'MacOS' / name)
        for name in parts:
            program(contents / name, 'int part;' if name.endswith('.dylib') else 'int main(void){return 0;}',
                    *(['-dynamiclib'] if name.endswith('.dylib') else []))
        return app

    def test_every_part_is_signed_and_sealed(self):
        app = self.app()
        for name in sign_ready.IN_PROCESS:
            self.assertFalse(signed(app / 'Contents' / name), name)
        sign_ready.sign(app, '-', False)
        for name in sign_ready.IN_PROCESS:
            self.assertTrue(signed(app / 'Contents' / name), name)
        self.assertTrue(signed(app, '--deep'))
        with (app / 'Contents/Helpers/ready-elf-aot').open('ab') as tool:
            tool.write(b'x')
        self.assertFalse(signed(app, '--deep'))

    def test_an_app_without_the_route_is_as_before(self):
        app = self.app(())
        sign_ready.sign(app, '-', False)
        self.assertTrue(signed(app, '--deep'))

    def test_half_of_the_route_or_a_link_is_refused(self):
        app = self.app(sign_ready.IN_PROCESS[:2])
        with self.assertRaisesRegex(ValueError, 'Incomplete in-process renderer: Helpers/ready-elf-aot'):
            sign_ready.sign(app, '-', False)
        tool = app / 'Contents/Helpers/ready-elf-aot'
        tool.parent.mkdir()
        tool.symlink_to('/usr/bin/true')
        with self.assertRaisesRegex(ValueError, 'Incomplete in-process renderer'):
            sign_ready.sign(app, '-', False)


class Installing(Folder):
    def test_products_go_where_the_launcher_looks(self):
        contents, engine, cache = self.root / 'Ready.app/Contents', self.root / 'engine', self.root / 'cache'
        for name in ('ReadyGPUClient', 'ReadyVulkanPresent', 'libvulkan.1', 'ReadyPyrowave', 'libpyrowave-shared.1'):
            (contents / 'Frameworks').mkdir(parents=True, exist_ok=True)
            (contents / f'Frameworks/{name}.dylib').write_text(name)
        for folder in ('Helpers', 'MacOS', 'Resources'):
            (contents / folder).mkdir()
        owner = contents / 'Helpers/ReadyGPUOwner'
        owner.write_bytes(b'current RK_TITLE door=%s')
        calls = []

        def build(output, headers, pyro, *rest, **named):
            calls.append(('renderer', rest, named))
            output.mkdir(parents=True, exist_ok=True)
            for name in ('ReadyNativeGPU', 'ReadyNativeLocal.dylib', 'ReadyNativeGPU-Licenses.txt'):
                (output / name).write_text(name)
            return output / 'ReadyNativeGPU'

        def client(out, output, archive=None):
            calls.append(('client', out, archive))
            (output / 'ReadyModernGPUClient.dylib').write_text('client')
            return output / 'ReadyModernGPUClient.dylib'

        def translator(work):
            calls.append(('translator', work))
            (work / 'ready-elf-aot').write_text('translator')
            (work / 'ready-elf-aot').chmod(0o755)
            return work / 'ready-elf-aot'
        kept = {name: getattr(build_ready, name) for name in ('shared_recipe', 'build_driver_translator', 'module_from_spec', 'spec_from_file_location')}
        self.addCleanup(lambda: [setattr(build_ready, name, value) for name, value in kept.items()])
        self.addCleanup(os.environ.update, {k: v for k, v in os.environ.items() if k.startswith('READY_')})
        for name, value in (('READY_ENGINE_OUTPUT', engine), ('READY_NATIVE_GAMES_WORK', cache), ('READY_NV_ARCHIVE', self.root / 'none')):
            self.addCleanup(os.environ.pop, name, None)
            os.environ[name] = str(value)
        build_ready.shared_recipe = lambda: types.SimpleNamespace(build_modern_client=client)
        build_ready.build_driver_translator = translator
        build_ready.spec_from_file_location = lambda name, path: types.SimpleNamespace(loader=types.SimpleNamespace(exec_module=lambda m: None))
        build_ready.module_from_spec = lambda spec: types.SimpleNamespace(build=build)
        with redirect_stdout(io.StringIO()):
            build_ready.install_native_games(self.root / 'Ready.app', self.root)
        self.assertEqual(calls, [('renderer', (), {}), ('client', engine, None), ('translator', cache)])
        for name, text in (('MacOS/ReadyNativeGPU', 'ReadyNativeGPU'), ('Frameworks/ReadyNativeLocal.dylib', 'ReadyNativeLocal.dylib'),
                           ('Frameworks/ReadyModernGPUClient.dylib', 'client'), ('Helpers/ready-elf-aot', 'translator')):
            self.assertEqual((contents / name).read_text(), text)
        self.assertTrue(os.access(contents / 'Helpers/ready-elf-aot', os.X_OK))
        self.assertEqual(owner.read_bytes(), b'current RK_TITLE door=%s')
        # Where the launcher looks for them, and what it needs beside them.
        swift = (ROOT / 'Sources/ReadyLauncher/Play/NativeInProcess.swift').read_text()
        for name in sign_ready.IN_PROCESS:
            self.assertIn('"' + name.removeprefix('Frameworks/') + '"', swift)
        (contents / 'Helpers/ready-elf-aot').unlink()
        (contents / 'Helpers/ready-elf-aot').symlink_to('/usr/bin/true')
        with self.assertRaisesRegex(ValueError, 'Unexpected native renderer destination'):
            build_ready.install_native_games(self.root / 'Ready.app', self.root)


class Sources(Folder):
    def test_sources_of_the_route_are_staged(self):
        crate = ROOT / 'Engine/NativeGames/aot'
        package_frontend.stage(self.root / 'support')
        files = {f['path'] for f in json.loads((self.root / 'support/frontend-package.json').read_text())['files']}
        wanted = {'Engine/Backend/SharedLKL/Join.h', 'Engine/Backend/SharedLKL/SignedAdmission.h', 'Engine/Backend/tests/title_client.c',
                  'Sources/ReadyLauncher/Play/NativeInProcess.swift', 'SessionHost/ReadySessionHost.c',
                  *(p.relative_to(ROOT).as_posix() for p in (ROOT / 'NativeEmbedding').glob('ReadyNative*')),
                  *(p.relative_to(ROOT).as_posix() for p in (ROOT / 'Tests/NativeLab').glob('*.py')),
                  *(p.relative_to(ROOT).as_posix() for p in crate.glob('src/*.rs'))}
        self.assertEqual(wanted - files, set())
        self.assertFalse([f for f in files if '/target/' in f or f.endswith('local.json')])
        if not crate.is_dir():
            self.skipTest('Engine/NativeGames/aot is not in this tree')
        self.assertLessEqual({'Engine/NativeGames/aot/Cargo.toml', 'Engine/NativeGames/aot/Cargo.lock'}, files)


if __name__ == '__main__':
    unittest.main()

# SPDX-License-Identifier: GPL-3.0-only
"""The private app, the preflight and the evidence of the in-process route.

Nothing here opens a card, starts Ready or a game. The app is a small one made here and signed ad hoc.
Its parts, its service and its driver are stand-ins: programs of this test under the names of the real
ones. They show that the lab puts parts together, starts them in order and refuses what does not agree.
They show nothing about the parts themselves.
"""
import contextlib
import io
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import struct
import subprocess as sp
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE/'Scripts' if (HERE/'Scripts').exists() else HERE.parents[1]/'Scripts')]
import common
import inprocess

os.umask(0o077)
GUEST, HOST, OWNER = 4100, 4000, 4050
CARD = (0x1002, 0x687f)


def quiet():
    return contextlib.redirect_stdout(io.StringIO())


def row(kind, start, end, a=0, b=0, c=0, d=0, thread=1):
    return struct.pack('<8Q', kind, start, end, a, b, c, d, thread)


def compiled(folder, name, source, *flags):
    file = folder/(name+'.c')
    file.write_text(source)
    sp.run(['/usr/bin/clang', '-arch', 'arm64', '-w', *flags, file, '-o', folder/name], check=True)
    return folder/name


# Stand-in for ready-elf-aot: a library with the description of contract C1 and the ELF file as it is, but
# for one instruction. That is all the lab reads of a translation.
STAND_IN_TRANSLATOR = '''#!{python} -B
import hashlib, os, subprocess, sys
from pathlib import Path
assert sys.argv[1:3] == ['prepare', '--cache']
cache, lines = Path(sys.argv[3]), []
for name in sys.argv[4:]:
    data = bytearray(Path(name).read_bytes())
    digest = hashlib.sha256(data).hexdigest()
    target = cache/(digest+'-1.dylib')
    if not target.exists():
        data[256:260] = b'\\x1f\\x20\\x03\\xd5'
        image, source = cache/'stand-in.bin', cache/'stand-in.s'
        image.write_bytes(data)
        source.write_text('.section __TEXT,__const\\n.p2align 3\\n.globl _ready_aot_image\\n_ready_aot_image:\\n.long 0x544f4152, 1, 508, 0\\n.byte '
            + ','.join(str(x) for x in bytes.fromhex(digest))+'\\n.quad Lelf - _ready_aot_image, 65536, 0, 0, 64\\n.long 1, 0\\n.p2align 4\\nLelf:\\n.incbin "'+str(image)+'"\\n')
        subprocess.run(['/usr/bin/clang', '-arch', 'arm64', '-dynamiclib', '-Wl,-no_warn_inits', str(source), '-o', str(target)], check=True)
        os.chmod(target, 0o600)
        source.unlink()
        image.unlink()
    lines.append(digest+'\\t'+name+'\\t'+str(target)+'\\n')
text = 'ready-elf-aot 1\\n'+''.join(lines)
manifest = cache/('manifest-'+hashlib.sha256(text.encode()).hexdigest()+'.txt')
manifest.write_text(text)
print(manifest)
'''


def elf(text):
    """A stand-in for a driver library: a segment of code, a segment of data, and nothing that runs."""
    code, data = 1024, 512
    head = b'\x7fELF\x02\x01\x01'+bytes(9)+struct.pack('<HHIQQQIHHHHHH', 3, 183, 1, 0, 64, 0, 0, 64, 56, 2, 0, 0, 0)
    head += struct.pack('<2I6Q', 1, 5, 0, 0, 0, code, code, 65536)+struct.pack('<2I6Q', 1, 6, code, code, 0, data, data, 65536)
    return (head+text.encode()*2000)[:code+data]


class AppCase(unittest.TestCase):
    """A small signed app, and a lab around it."""
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory(dir=HERE/'tmp' if (HERE/'tmp').is_dir() else None)
        cls.addClassCleanup(folder.cleanup)
        cls.top = Path(folder.name).resolve()
        cls.source = cls.top/'development/Ready.app'
        contents = cls.source/'Contents'
        for sub in ('MacOS', 'Frameworks', 'Helpers', 'Resources/Engine/linux/amd', 'Resources/Engine/linux/nvidia/lib',
                    'Resources/ReadySupport/Build', 'Resources/ReadySupport/Engine/Backend/SharedLKL'):
            (contents/sub).mkdir(parents=True)
        (contents/'Info.plist').write_bytes(plistlib.dumps(dict(CFBundleExecutable='ReadyEngine', CFBundleIdentifier='org.ready.test.stand-in', CFBundlePackageType='APPL')))
        shutil.move(compiled(cls.top, 'ReadyEngine', 'int main(void){return 0;}'), contents/'MacOS/ReadyEngine')
        for place in ('Helpers/ReadyGPUOwner', 'Resources/ReadySupport/Build/ReadySessionHost'):
            shutil.move(compiled(cls.top, Path(place).name, f'char text[]="{place}";int main(void){{return text[0];}}'), contents/place)
        for name in ('ReadyGPUOwner', 'libReadyLauncherUI'):
            shutil.move(compiled(cls.top, name+'.dylib', f'char {name.lower()}[]="{name} READY_NATIVE_IN_PROCESS";', '-dynamiclib'), contents/'Frameworks'/(name+'.dylib'))
        (contents/'Resources/ReadyNativeGPU-Licenses.txt').write_text('Ready changes in a.\nLicense\n')
        engine = contents/'Resources/Engine'
        (engine/'linux-gpu-profile.conf').write_text('amd.icd=@/linux/amd/libvulkan_radeon.so\nnvidia.icd=@/linux/nvidia/lib/libEGL_nvidia.so.1.2\n')
        (engine/'linux/amd/libvulkan_radeon.so').write_bytes(elf('radv'))
        for name in ('libEGL_nvidia', *common.NVIDIA_LIBRARIES):
            (engine/f'linux/nvidia/lib/{name}.so.1.2').write_bytes(elf(name))
        for nested in ('Helpers/ReadyGPUOwner', 'Frameworks/ReadyGPUOwner.dylib', 'Frameworks/libReadyLauncherUI.dylib', 'Resources/ReadySupport/Build/ReadySessionHost', ''):
            common.sign('-', contents/nested if nested else cls.source)

    def setUp(self):
        folder = tempfile.TemporaryDirectory(dir=self.top)
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)/'lab'
        for sub in ('RendererLocal', 'Runtime', 'Build', 'Engine/Backend/SharedLKL', 'parts'):
            (self.root/sub).mkdir(parents=True)
        (self.root/'local.json').write_text(json.dumps(dict(app=str(self.source), sdk='/nonexistent')))
        self.commands = []
        real = sp.run

        def run(command, *args, **kw):
            if str(command[0]).endswith('/make'):
                return sp.CompletedProcess(command, 0)
            self.commands.append([str(x) for x in command])
            return real(command, *args, **kw)
        for change in (patch.object(inprocess, 'ROOT', self.root), patch.object(inprocess, 'signing_identity', lambda _: '-'),
                       patch.object(inprocess.sp, 'run', run)):
            change.start()
            self.addCleanup(change.stop)

    def parts(self, **texts):
        """Stand-ins with the exports that the contracts ask for."""
        made, parts = self.root/'parts', {}
        exports = dict(renderer='int ready_native_local_start(void*h){return 0;} int ready_native_local_stop(void){return 0;}',
                       client='int ready_direct_vulkan_acquire_backend_v1(void*g){return 0;} int ready_vulkan_modern_abi_v1(void){return 2;}')
        for name, code in exports.items():
            parts[name] = compiled(made, name+'.dylib', code+f' char mark[]="{texts.get(name, name)}";', '-dynamiclib')
        parts['owner'] = compiled(made, 'owner', f'char mark[]="RK_TITLE {texts.get("owner", "")}";int main(void){{return mark[0];}}')
        parts['session'] = compiled(made, 'session', 'int main(void){return 0;}')
        for name in ('owner', 'session'):
            common.sign('-', parts[name])
        parts['translator'] = made/'ready-elf-aot'
        parts['translator'].write_text(STAND_IN_TRANSLATOR.format(python=sys.executable))
        parts['translator'].chmod(0o755)
        return parts

    def staged(self, quick=False, **texts):
        with quiet() as text:
            app = inprocess.stage({}, self.parts(**texts), quick=quick)
        return app, text.getvalue()


class Stage(AppCase):
    def signatures(self):
        return [c for c in self.commands if 'codesign' in c[0] and '--force' in c and '/Runtime/' in c[-1]]

    def test_first_stage_then_nothing_then_one_part(self):
        before = inprocess.inventory(self.source)
        app, text = self.staged()
        self.assertIn('Signed', text)
        self.assertEqual(inprocess.staged_app(stand_ins=True), app)
        sp.run(['codesign', '--verify', '--deep', '--strict', app], check=True)
        first = {name: (app/place).stat().st_ino for name, place in inprocess.PLACES.items() if (app/place).exists()}

        self.commands.clear()
        _, text = self.staged()
        self.assertIn('Nothing to sign', text)
        self.assertEqual(self.signatures(), [])
        self.assertFalse(any('--deep' in c for c in self.commands), 'an untouched development app was read again')

        self.commands.clear()
        _, text = self.staged(renderer='another')
        self.assertIn('Signed renderer and', text)
        signed = [Path(c[-1]).name for c in self.signatures()]
        self.assertEqual(signed, ['ReadyNativeLocal.dylib', 'Ready.app'], 'only the changed part and the seal')
        self.assertIn(b'another', (app/inprocess.RENDERER).read_bytes())
        self.assertNotEqual(first['renderer'], (app/inprocess.RENDERER).stat().st_ino)
        sp.run(['codesign', '--verify', '--deep', '--strict', app], check=True)
        self.assertEqual(before, inprocess.inventory(self.source), 'the development app was written')
        self.assertEqual(sorted(p.name for p in inprocess.stage_root().iterdir()), ['Aot', 'Modern'], 'scratch folders were left')

    def test_quick_leaves_the_seal_and_the_next_stage_makes_it(self):
        app, _ = self.staged()
        seal = (app/common.LOCAL_SEAL).read_bytes()
        self.commands.clear()
        _, text = self.staged(quick=True, renderer='another')
        self.assertIn('Signed renderer. The app', text)
        self.assertEqual([Path(c[-1]).name for c in self.signatures()], ['ReadyNativeLocal.dylib'])
        self.assertEqual(seal, (app/common.LOCAL_SEAL).read_bytes())
        self.assertEqual(inprocess.receipt()['unsealed'], ['renderer'])
        inprocess.staged_app(stand_ins=True)
        self.assertIn('older than renderer', self.staged(quick=True, renderer='another')[1])
        self.commands.clear()
        self.staged(renderer='another')
        self.assertEqual([Path(c[-1]).name for c in self.signatures()], ['Ready.app'])
        self.assertEqual(inprocess.receipt()['unsealed'], [])
        sp.run(['codesign', '--verify', '--deep', '--strict', app], check=True)
        # The renderer reads the owner's entry in the seal: that one is never left behind.
        self.commands.clear()
        self.staged(quick=True, renderer='another', owner='another')
        self.assertIn('Ready.app', [Path(c[-1]).name for c in self.signatures()])

    def test_a_touched_app_is_refused_and_made_again(self):
        app, _ = self.staged()
        with (app/'Contents/Resources/ReadyNativeGPU-Licenses.txt').open('a') as file:
            file.write('changed\n')
        with self.assertRaisesRegex(RuntimeError, 'has changed since it was checked'):
            inprocess.staged_app(stand_ins=True)
        _, text = self.staged()
        self.assertIn('making it again', text)
        self.assertEqual(inprocess.staged_app(stand_ins=True), app)

    def test_a_failed_stage_leaves_the_last_one(self):
        app, _ = self.staged()
        before = inprocess.inventory(app)
        source = inprocess.inventory(self.source)
        for step in ('sign', 'check_seal', 'swap'):
            with self.subTest(step), patch.object(inprocess, step, side_effect=RuntimeError('stopped here')), self.assertRaisesRegex(RuntimeError, 'stopped here'):
                self.staged(client='another')
            self.assertEqual(before, inprocess.inventory(app))
            self.assertEqual(source, inprocess.inventory(self.source), 'the development app was written')
            self.assertEqual(sorted(p.name for p in inprocess.stage_root().iterdir()), ['Aot', 'Modern'])

    def test_an_app_in_use_is_not_taken_away(self):
        parts = self.parts()
        parts['session'] = compiled(self.root/'parts', 'waiting', '#include <unistd.h>\nint main(void){sleep(60);return 0;}')
        common.sign('-', parts['session'])
        with quiet():
            app = inprocess.stage({}, parts)
        program = app/inprocess.SESSION
        before = inprocess.inventory(app)
        # Under another name, as the owner has after its exec.
        session = sp.Popen(['another name'], executable=program)
        try:
            with quiet():
                inprocess.stage({}, parts)     # Nothing to replace: allowed.
            changed = dict(parts, renderer=self.parts(renderer='another')['renderer'])
            with quiet(), self.assertRaisesRegex(RuntimeError, f'The private app is running, process {session.pid}'):
                inprocess.stage({}, changed)
            self.assertEqual(before, inprocess.inventory(app))
        finally:
            session.kill()
            session.wait()
        with quiet():
            inprocess.stage({}, changed)
        self.assertNotEqual(before, inprocess.inventory(app))
        self.assertEqual(sorted(p.name for p in inprocess.stage_root().iterdir()), ['Aot', 'Modern'])

    def test_a_given_part_that_is_gone_leaves_that_of_the_development_app(self):
        launcher = compiled(self.root/'parts', 'libReadyLauncherUI.dylib', 'char text[]="rebuilt READY_NATIVE_IN_PROCESS";', '-dynamiclib')
        with quiet():
            app = inprocess.stage({'host': launcher}, self.parts())
        self.assertIn(b'rebuilt', (app/inprocess.HOST).read_bytes())
        (self.root/'RendererLocal/Given/libReadyLauncherUI.dylib').unlink()
        _, text = self.staged()
        self.assertIn('has host of before, which is no longer here', text)
        self.assertEqual(common.digest(app/inprocess.HOST), common.digest(self.source/inprocess.HOST))
        self.assertNotIn('host', inprocess.receipt()['parts'])
        sp.run(['codesign', '--verify', '--deep', '--strict', app], check=True)

    def test_the_seal_is_checked_against_the_source_and_the_signature(self):
        app, _ = self.staged()
        places = [inprocess.PLACES[n] for n in inprocess.receipt()['parts']]
        inprocess.check_seal(app, self.source, places)
        with self.assertRaisesRegex(RuntimeError, 'outside its own parts'):
            inprocess.check_seal(app, self.source, [p for p in places if p != inprocess.CLIENT])
        seal = app/common.LOCAL_SEAL
        whole = seal.read_bytes()
        seal.write_bytes(whole+b'\n')
        with self.assertRaisesRegex(RuntimeError, 'does not carry this resource seal'):
            inprocess.check_seal(app, self.source, places)
        seal.write_bytes(whole)
        with (app/inprocess.TRANSLATOR).open('a') as file:
            file.write('# another\n')
        with self.assertRaises((RuntimeError, sp.CalledProcessError)):
            inprocess.check_seal(app, self.source, places)

    def test_stand_ins_never_start_a_game_and_missing_parts_are_named(self):
        self.staged()
        with self.assertRaisesRegex(RuntimeError, 'has stand-ins: client, owner, renderer, session, translator'):
            inprocess.staged_app()
        parts = self.parts()
        del parts['renderer'], parts['translator']
        (self.root/'Engine/NativeGames').mkdir(parents=True)
        (self.root/'Engine/NativeGames/build.py').write_text('# no local library\n')
        with self.assertRaises(inprocess.Missing) as error, quiet():
            inprocess.stage({}, parts)
        self.assertIn('renderer: ', str(error.exception))
        self.assertIn('translator: Engine/NativeGames/aot', str(error.exception))

    def test_a_part_that_breaks_a_contract_is_refused(self):
        for name, code, reason in (('renderer', 'int ready_native_local_start(void*h){return 0;}', 'does not export _ready_native_local_stop'),
                                   ('client', 'int ready_direct_vulkan_acquire_backend_v1(void*g){return 0;} int ready_vulkan_modern_abi_v1(void){return 2;}'
                                              'const char *n="os_set_custom_x18_abi_enabled";', 'does not switch x18')):
            parts = self.parts()
            parts[name] = compiled(self.root/'parts', 'bad.dylib', code, '-dynamiclib')
            with self.subTest(name), quiet(), self.assertRaisesRegex(RuntimeError, reason):
                inprocess.stage({}, parts)

    def test_a_changed_source_of_a_built_part_is_noticed(self):
        self.staged()
        record = json.loads(inprocess.record_file().read_text())
        document = inprocess.receipt()
        document['stand_ins'] = []
        for name in inprocess.SOURCES:
            places, skip = inprocess.SOURCES[name]
            record[name].update(stand_in=False, inputs=inprocess.fingerprint(*places, skip=skip))
        inprocess.record_file().write_text(json.dumps(record))
        (inprocess.stage_folder()/'receipt.json').write_text(json.dumps(document))
        inprocess.staged_app()
        (self.root/'SessionHost').mkdir()
        (self.root/'SessionHost/ReadySessionHost.c').write_text('int main(void){return 1;}')
        with self.assertRaisesRegex(RuntimeError, 'The sources of session have changed'):
            inprocess.staged_app()

    def test_translation_is_checked_against_the_driver_on_the_disk(self):
        app, _ = self.staged()
        figures = json.loads((inprocess.aot_folder()/'figures.json').read_text())
        self.assertEqual({v: f['libraries'] for v, f in figures.items()}, {'amd': 1, 'nvidia': 6})
        self.assertEqual(figures['amd']['modules'][0]['patched'], 1)
        manifest = Path(figures['nvidia']['manifest'])
        inprocess.check_translation(app, 'nvidia', manifest)
        with self.assertRaisesRegex(RuntimeError, 'no translation in the manifest'):
            inprocess.check_translation(app, 'amd', manifest)
        text = manifest.read_text()
        manifest.write_text(text+'\n')
        with self.assertRaisesRegex(RuntimeError, 'not the one its name says'):
            inprocess.check_translation(app, 'nvidia', manifest)
        manifest.write_text(text)
        library = next(iter(inprocess.read_manifest(manifest).values()))[1]
        whole = library.read_bytes()
        library.write_bytes(whole.replace(struct.pack('<4I', 0x544f4152, 1, 508, 0), struct.pack('<4I', 0x544f4152, 1, 507, 0)))
        with self.assertRaisesRegex(RuntimeError, 'not a translation for thread slot 508'):
            inprocess.check_translation(app, 'nvidia', manifest)
        library.write_bytes(whole[:-1])
        with self.assertRaises((RuntimeError, sp.CalledProcessError)):
            inprocess.check_translation(app, 'nvidia', manifest)

    def test_every_byte_of_a_translation_is_compared(self):
        app, _ = self.staged()
        manifest = Path(json.loads((inprocess.aot_folder()/'figures.json').read_text())['amd']['manifest'])
        (elf_file, (_, library)), = inprocess.read_manifest(manifest).items()
        image, elf_file, whole = inprocess.read_image(library), Path(elf_file), library.read_bytes()
        self.assertEqual(inprocess.changed_words(elf_file, library, image), 1)
        at = whole.index(elf_file.read_bytes()[:64])
        for place, reason in ((300, None), (1100, 'changed its data')):
            library.write_bytes(whole[:at+place]+b'\xff'+whole[at+place+1:])
            if reason:
                with self.assertRaisesRegex(RuntimeError, reason):
                    inprocess.changed_words(elf_file, library, image)
            else:
                self.assertEqual(inprocess.changed_words(elf_file, library, image), 2)
                common.sign('-', library)
                with self.assertRaisesRegex(RuntimeError, '2 instructions of libvulkan_radeon.so differ in its translation, which says 1'):
                    inprocess.check_translation(app, 'amd', manifest, whole=True)

    def test_the_tool_that_fails_stops_the_stage(self):
        parts = self.parts()
        parts['translator'].write_text(f'#!{sys.executable}\nimport sys\nsys.exit("unproved instruction at 0x40")\n')
        with quiet(), self.assertRaisesRegex(RuntimeError, 'could not prepare the driver of Vega 64:\nunproved instruction at 0x40'):
            inprocess.stage({}, parts)


class Preflight(AppCase):
    def test_every_problem_is_named_before_a_start(self):
        title = compiled(self.root/'parts', 'title', 'int main(void){return 0;}', '-mmacosx-version-min=15.5')
        problems = inprocess.preflight('amd', title)
        self.assertEqual(len(problems), 2)
        self.assertIn('No private app', problems[0])
        self.assertIn('injected library is not built', problems[1])
        self.staged()
        problems = inprocess.preflight('amd', title)
        self.assertTrue(any('stand-ins' in p for p in problems), problems)
        document = inprocess.receipt()
        document['stand_ins'] = []
        (inprocess.stage_folder()/'receipt.json').write_text(json.dumps(document))
        shim = compiled(self.root/'Build', 'libReadyHostedGame.dylib', 'char names[]="READY_NATIVE_LOCAL_LIBRARY";', '-dynamiclib')
        with patch.object(inprocess, 'staged_app', lambda: inprocess.stage_folder()/'Ready.app'):
            self.assertEqual(inprocess.preflight('amd', title), [])
            shim.unlink()
            compiled(self.root/'Build', 'libReadyHostedGame.dylib', 'char names[]="other";', '-dynamiclib')
            self.assertIn('does not know READY_NATIVE_LOCAL', inprocess.preflight('amd', title)[0])
            (inprocess.aot_folder()/'figures.json').write_text('{}')
            self.assertIn('is not translated', ' '.join(inprocess.preflight('amd', title)))

    def test_launcher_without_the_route_is_refused(self):
        app, _ = self.staged()
        inprocess.check_launcher(app)
        (app/inprocess.HOST).write_bytes(b'another launcher')
        with self.assertRaisesRegex(RuntimeError, 'does not know READY_NATIVE_IN_PROCESS'):
            inprocess.check_launcher(app)

    def test_title_abi_and_rights(self):
        folder = self.root/'parts'
        modern = compiled(folder, 'modern', 'int main(void){return 0;}', '-mmacosx-version-min=15.5')
        self.assertEqual(inprocess.check_title(modern)['abi'], 'standard')
        old = compiled(folder, 'old', 'int main(void){return 0;}', '-mmacosx-version-min=11.0', '-Wl,-platform_version,macos,11.0,11.0')
        with self.assertRaisesRegex(RuntimeError, 'keeps x18'):
            inprocess.check_title(old)
        rights = folder/'rights.plist'
        for names, lacking in ((('allow-dyld-environment-variables', 'disable-library-validation'), None),
                               (('allow-dyld-environment-variables', ), 'disable-library-validation'), ((), 'allow-dyld-environment-variables and disable')):
            rights.write_bytes(plistlib.dumps({'com.apple.security.cs.'+n: True for n in names}))
            common.sign('-', modern, '--options', 'runtime', '--entitlements', str(rights))
            if lacking:
                with self.assertRaisesRegex(RuntimeError, lacking):
                    inprocess.check_title(modern)
            else:
                inprocess.check_title(modern)


class Run:
    """The files of one finished in-process run, as every source would have written them."""
    def __init__(self, root):
        self.root = root
        for sub in ('raw', 'processes'):
            (root/sub).mkdir()
        self.log = ('READY_NATIVE_METAL adapter=1002:687f driver=3 vulkan=1.4.363\n'
                    f'READY_NATIVE_ROUTE v=1 phase=open pid={GUEST} vendor=1002 device=687f mode=2 abi=1\n'
                    f'READY_NATIVE_ROUTE v=1 phase=closed pid={GUEST} submitted=3 deferred=0 receipts=0 async=3 serial=3 errors=0\n')
        self.admission = f'RK_TITLE door=/private/tmp/x/p1\nRK_TITLE admitted={GUEST}\nRK_TITLE ended={GUEST}\n'
        self.rows = {f'lab-{GUEST}': row(50, 9, 9, 3, 1, 1, 16384)+row(92, 9, 9, GUEST, 8),
                     f'metal-{GUEST}': b''.join(row(15, 100+i, 101+i, 5, 6, i, 1) for i in (1, 2, 3)),
                     f'transport-{GUEST}': row(22, 10, 10, 2, 1, 1, 0)+row(20, 11, 12, 6, 80, 1)+b''.join(row(28, 200+i, 201+i, 1, i, 5) for i in (1, 2, 3)),
                     f'renderer-{GUEST}': row(94, 100, 150, 1, 2, 3), f'host-{HOST}': row(1, 300, 310, 7, 99, 305)}
        self.processes = [(HOST, 1, 1, 5000, 90, 'session', '/x/title-keeper'), (OWNER, HOST, 1, 5000, 90, 'service', '/x/Ready.app/Contents/Helpers/ReadyGPUOwner'),
                          (OWNER+1, HOST, 2, 4999, 88, 'envoy', '/x/Ready.app/Contents/Helpers/ReadyGPUOwner'), (GUEST, HOST, 10, 4000, 80, 'title', '/x/Title')]
        self.whole = 'complete'

    def write_processes(self, folder):
        lines = ['pid,parent,started_us,first_ns,last_ns,samples,role,path']
        lines += [f'{pid},{parent},1,{first},{last},{samples},{role},"{path}"' for pid, parent, first, last, samples, role, path in self.processes]
        lines += [f'0,0,0,1,6000,91,{self.whole},""']
        (folder/'processes.csv').write_text('\n'.join(lines)+'\n')

    def check(self, **options):
        for file in (self.root/'raw').iterdir():
            file.unlink()
        for name, data in self.rows.items():
            (self.root/f'raw/{name}.rnp').write_bytes(data)
        self.write_processes(self.root/'processes')
        return inprocess.route_evidence(self.root, options.pop('guest', GUEST), CARD, log=self.log, admission=self.admission,
                                        processes=self.root/'processes', host=HOST, mode=2, images=options.pop('images', True), **options)


class Evidence(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder, self.made = Path(folder.name), 0

    def fresh(self):
        self.made += 1
        (self.folder/str(self.made)).mkdir()
        return Run(self.folder/str(self.made))

    def refuses(self, reason, change, **options):
        run = self.fresh()
        change(run)
        with self.subTest(reason), self.assertRaisesRegex(RuntimeError, reason):
            run.check(**options)

    def test_all_sources_agree(self):
        run = self.fresh()
        result = run.check()
        self.assertEqual(set(result['pid'].values()), {GUEST})
        self.assertEqual((result['owner']['owner'], result['pictures'], result['receipts']['completed']), (OWNER, 1, 3))
        self.assertEqual(json.loads((run.root/'route-evidence.json').read_text())['route'], 'in-process')
        # The launcher repeats the lines of the door in its own log.
        run.admission = run.admission.replace('RK_TITLE', 'READY_NATIVE_TITLE')
        run.check()

    def test_every_source_must_name_the_timed_process(self):
        def log(old, new):
            return lambda r: setattr(r, 'log', r.log.replace(old, new))

        def admission(old, new):
            return lambda r: setattr(r, 'admission', r.admission.replace(old, new))

        def move(name, to):
            return lambda r: r.rows.__setitem__(to, r.rows.pop(name))
        other = GUEST+7
        self.refuses('opened in process', log(f'phase=open pid={GUEST}', f'phase=open pid={other}'))
        self.refuses('Another process closed', log(f'phase=closed pid={GUEST}', f'phase=closed pid={other}'))
        self.refuses('admitted process', admission(f'admitted={GUEST}', f'admitted={other}'))
        self.refuses('did not see the admitted title end', admission(f'ended={GUEST}', f'ended={other}'))
        for name in ('metal', 'transport', 'lab'):
            self.refuses('Trace of another process', move(f'{name}-{GUEST}', f'{name}-{other}'))
        self.refuses('Separate renderer evidence', move(f'renderer-{GUEST}', f'renderer-{other}'))
        self.refuses('received by another program', move(f'host-{HOST}', f'host-{other}'))
        self.refuses('did not sign the trace', lambda r: r.rows.__setitem__(f'lab-{GUEST}', row(50, 9, 9, 3, 1, 1, 16384)+row(92, 9, 9, other, 8)))
        self.refuses('processes of the title that were seen', lambda r: r.processes.__setitem__(3, (other, *r.processes[3][1:])))
        # The number that the session gives is not special: if it is the odd one out, the run is refused too.
        self.refuses('processes of the title that were seen', lambda r: None, guest=other)

    def test_missing_sources_are_refused(self):
        self.refuses('no single admission', lambda r: setattr(r, 'admission', ''))
        self.refuses('did not open a door', lambda r: setattr(r, 'admission', ''.join(r.admission.splitlines(True)[1:])))
        self.refuses('in this order', lambda r: setattr(r, 'admission', ''.join(r.admission.splitlines(True)[i] for i in (0, 2, 1))))
        self.refuses('gave the title up: lost', lambda r: setattr(r, 'admission', r.admission+'READY_NATIVE_TITLE failed=lost\n'))
        self.refuses('refused the title: reason 5', lambda r: setattr(r, 'admission', 'RK_TITLE door=/x\nRK_TITLE refused=5\n'))
        self.refuses('did not say once where it opened', lambda r: setattr(r, 'log', r.log.splitlines()[0]))
        self.refuses('did not say once where it opened', lambda r: setattr(r, 'log', r.log+r.log.splitlines()[1]+'\n'))
        self.refuses('another adapter', lambda r: setattr(r, 'log', r.log.replace('adapter=1002:687f', 'adapter=106b:0001')))
        self.refuses('not the card', lambda r: setattr(r, 'log', r.log.replace('vendor=1002 device=687f', 'vendor=10de device=1e07')))
        self.refuses('preserved-x18', lambda r: setattr(r, 'log', r.log.replace('abi=1', 'abi=2')))
        self.refuses('No picture', lambda r: r.rows.pop(f'host-{HOST}'))
        self.refuses('did not sign the trace', lambda r: r.rows.pop(f'lab-{GUEST}'))
        self.refuses('left no trace', lambda r: r.rows.pop(f'metal-{GUEST}'))
        self.refuses('did not set up one renderer in its own process', lambda r: r.rows.pop(f'transport-{GUEST}'))
        self.refuses('watch of the processes is not complete', lambda r: setattr(r, 'whole', 'incomplete'))
        self.refuses('owner of the card was not seen', lambda r: r.processes.pop(1))
        self.refuses('did not cover the life', lambda r: r.processes.__setitem__(1, (*r.processes[1][:3], 3000, *r.processes[1][4:])))
        self.refuses('was not seen in one process of its own', lambda r: r.processes.__setitem__(1, (*r.processes[1][:5], 'service', '/x/ReadyEngine')))

    def test_receipts_must_be_whole(self):
        def closed(old, new):
            return lambda r: setattr(r, 'log', r.log.replace(old, new))
        self.refuses('did not complete', closed('errors=0', 'errors=1'))
        self.refuses('did not complete', closed('submitted=3', 'submitted=0'))
        self.refuses('did not complete', closed('submitted=3', 'submitted=4'))
        self.refuses('count different completions', closed('async=3 serial=3', 'async=5 serial=5'))
        self.refuses('missing in the trace, came twice', lambda r: r.rows.__setitem__(f'transport-{GUEST}', r.rows[f'transport-{GUEST}']+row(28, 400, 401, 1, 3)))
        setup = row(22, 10, 10, 2, 1, 1, 0)
        self.refuses('out of order', lambda r: r.rows.__setitem__(f'transport-{GUEST}', setup+b''.join(row(28, 200+i, 201+i, 1, n) for i, n in enumerate((3, 1, 2)))))
        # The closing account is one source. The trace of the title is another, and has to say the same.
        self.refuses('count different completions', lambda r: r.rows.__setitem__(f'transport-{GUEST}', setup))
        self.refuses('counts 3 submissions and the trace of the title 1', lambda r: r.rows.__setitem__(f'metal-{GUEST}', row(15, 101, 102, 5, 6, 1, 1)))
        self.refuses('counts 3 submissions and the trace of the title 0', lambda r: r.rows.__setitem__(f'metal-{GUEST}', row(18, 101, 102)))

        def abrupt(r):
            r.log = '\n'.join(r.log.splitlines()[:2])+'\n'
        run = self.fresh()
        abrupt(run)
        self.assertIn('without a closing account', run.check()['receipts']['source'])

        def silent(r):
            abrupt(r)
            r.rows[f'transport-{GUEST}'] = row(22, 10, 10, 2, 1, 1, 0)
        self.refuses('No receipt of a completed submission', silent)

        # A card that is lost ends the title too, as its own destructors do, and also without a closing account.
        def lost(r):
            abrupt(r)
            r.rows[f'metal-{GUEST}'] += row(15, 104, 105, 5, 6, 4, 1)
            r.rows[f'transport-{GUEST}'] += row(28, 300, 301, 2, 4)
        self.refuses('1 submissions of the title failed, the first is number 4', lost)
        for line in ('first failed submission=4: VK_ERROR_DEVICE_LOST', 'the card did not stop in time', 'refused: no driver from the GPU owner: -3'):
            def told(r):
                abrupt(r)
                r.log += f'READY_NATIVE_LOCAL {line}\n'
            self.refuses('The renderer reported a failure: READY_NATIVE_LOCAL '+line, told)
        # Two submissions on their way at the end are ordinary. Two of which one was made long before are not.
        def waiting(apart):
            def change(r):
                abrupt(r)
                r.rows[f'metal-{GUEST}'] += b''.join(row(15, 1000+k*apart, 1001+k*apart, 5, 6, 4+k, 1) for k in range(2))
            return change
        run = self.fresh()
        waiting(10**8)(run)
        self.assertEqual(run.check()['receipts'], dict(source='trace, the title ended without a closing account', completed=3, submitted=5))
        self.refuses('2 submissions of more than a second have no answer', waiting(2*10**9))
        # A title that aborts takes the last rows of its files with it. In one of 24 saved benchmarks those were the
        # rows of three submissions whose completions are there.
        def unwritten(late):
            def change(r):
                abrupt(r)
                r.rows[f'metal-{GUEST}'] = row(15, 101, 102, 5, 6, 1, 1)
                r.rows[f'transport-{GUEST}'] = row(22, 10, 10, 2, 1, 1, 0)+b''.join(row(28, 200+i*late, 201+i*late, 1, i, 5) for i in (1, 2, 3))
            return change
        run = self.fresh()
        unwritten(10**7)(run)
        self.assertEqual(run.check()['receipts'], dict(source='trace, the title ended without a closing account', completed=3, submitted=3))
        self.refuses('The trace of the submissions ends before that of their completions', unwritten(10**9))
        # The same after a closing account, if the title crashed and only then.
        run = self.fresh()
        run.rows[f'metal-{GUEST}'] = row(15, 101, 102, 5, 6, 1, 1)
        run.rows[f'transport-{GUEST}'] = row(22, 10, 10, 2, 1, 1, 0)+row(28, 201, 202, 1, 1, 5)
        self.assertEqual(run.check(cut=True)['receipts'], dict(source='closing account', completed=3, submitted=3))
        with self.assertRaisesRegex(RuntimeError, 'count different completions'):
            run.check()
        # A picture that could not be made is no lost work of the title. It is told.
        run = self.fresh()
        run.rows[f'transport-{GUEST}'] += row(28, 300, 301, 4, 1)
        self.assertEqual(run.check()['pictures_failed'], 1)

    def test_a_partial_profile_is_refused(self):
        self.refuses('The renderer left no trace', lambda r: r.rows.pop(f'renderer-{GUEST}'))
        self.refuses('The renderer left no trace', lambda r: r.rows.__setitem__(f'renderer-{GUEST}', b''))
        self.refuses('A segment of the metal trace is missing', lambda r: r.rows.__setitem__(f'metal-{GUEST}.2', row(18, 1, 2)))
        self.refuses('A segment of the transport trace is missing', lambda r: r.rows.__setitem__(f'transport-{GUEST}.1', r.rows.pop(f'transport-{GUEST}')))
        for name in (f'metal-{GUEST}', f'renderer-{GUEST}', f'host-{HOST}'):
            self.refuses('says that it lost rows', lambda r: r.rows.__setitem__(name, r.rows[name]+row(63, 500, 500, 64)+b'cut'))
        # Whole ones pass in as many segments as there are, taken by number and not by name.
        run = self.fresh()
        run.log = run.log.replace('submitted=3', 'submitted=12').replace('async=3 serial=3', 'async=12 serial=12')
        run.rows[f'metal-{GUEST}'] = b''.join(row(15, 100+i, 101+i, 5, 6, i, 1) for i in range(1, 13))
        run.rows[f'transport-{GUEST}'] = row(22, 10, 10, 2, 1, 1, 0)
        run.rows.update({f'transport-{GUEST}.{i}': row(28, 200+i, 201+i, 1, i, 5) for i in range(1, 13)})
        self.assertEqual(run.check()['receipts']['completed'], 12)

    def wire(self, r):
        """What a run with the separate renderer leaves."""
        r.log = 'READY_NATIVE_METAL adapter=1002:687f driver=3 vulkan=1.4.363\nREADY_NATIVE_METAL PyroWave 1920x1080\n'
        r.admission = f'RK_SERVICE program={GUEST+7} role=game\n'
        r.rows[f'renderer-{GUEST+7}'] = r.rows.pop(f'renderer-{GUEST}')
        r.rows[f'transport-{GUEST}'] = row(22, 10, 10, 1, 1, 1, 0)+row(20, 11, 12, 6, 80, 2)
        r.processes.append((GUEST+7, OWNER, 5, 4500, 85, 'renderer', '/x/Ready.app/Contents/MacOS/ReadyNativeGPU'))

    def test_a_run_with_two_processes_never_passes(self):
        good = self.fresh()
        self.refuses('A separate renderer process ran', self.wire)
        # Not even when every other source of it is replaced by the one of an in-process run.
        for kept in ('processes', 'renderer trace', 'transport trace', 'log', 'admission'):
            run = self.fresh()
            separate = self.fresh()
            self.wire(separate)
            if kept == 'processes':
                run.processes = separate.processes
            elif kept == 'renderer trace':
                run.rows[f'renderer-{GUEST+7}'] = separate.rows[f'renderer-{GUEST+7}']
            elif kept == 'transport trace':
                run.rows[f'transport-{GUEST}'] = separate.rows[f'transport-{GUEST}']
            elif kept == 'log':
                run.log = separate.log
            else:
                run.admission = separate.admission
            with self.subTest(kept), self.assertRaises(RuntimeError):
                run.check()
        good.check()

    def test_benchmark_reads_the_session_of_the_launcher(self):
        run = self.fresh()
        run.check()
        session = dict(schema=1, hosted=True, gameStarted=True, contextReleased=True, supervisorExited=True, exitStatus=134,
                       nativeGPU=dict(metalExecution='in-process', vendor=CARD[0], device=CARD[1], dedicated=True, ownerExit=0, titlePID=GUEST))
        path = run.root/'session-result.json'
        (run.root/'stderr.log').write_text(run.admission.replace('RK_TITLE', 'READY_NATIVE_TITLE'))
        (run.root/'game.log').write_text(run.log)

        def check():
            path.write_text(json.dumps(session))
            with quiet() as text:
                return inprocess.benchmark_evidence(run.root, GUEST, HOST, CARD), text.getvalue()
        result, text = check()
        self.assertEqual(result['title_status'], 134)
        self.assertIn('WARNING: the title ended with status 134', text)
        for change, reason in ((dict(appleFallback=True), "Mac's GPU"), (dict(metalExecution='renderer-process'), 'did not start the title for this route'),
                               (dict(device=1), 'another card'), (dict(ownerExit=70), 'owner of the card ended with 70'),
                               (dict(ownerExit=None), 'owner of the card ended with None'),
                               (dict(titlePID=GUEST+7), f'admit process {GUEST+7}, not the timed title {GUEST}'), (dict(titlePID=None), 'admit process None')):
            kept = dict(session['nativeGPU'])
            session['nativeGPU'].update(change)
            with self.subTest(reason), self.assertRaisesRegex(RuntimeError, reason):
                check()
            session['nativeGPU'] = kept
        # An owner that also serves the library stays after the title.
        del session['nativeGPU']['ownerExit']
        session['nativeGPU']['dedicated'] = False
        check()
        # Lines of the route that Ready itself wrote are those of another renderer, with or without the title's.
        admission = (run.root/'stderr.log').read_text()
        (run.root/'stderr.log').write_text(admission+run.log)
        for text in (run.log, 'nothing of the route\n'):
            (run.root/'game.log').write_text(text)
            with self.assertRaisesRegex(RuntimeError, 'not in the one log'):
                check()

    def test_a_second_look_at_a_saved_run_writes_nothing(self):
        run = self.fresh()
        run.check()
        (run.root/'session-result.json').write_text(json.dumps(dict(schema=1, hosted=True, gameStarted=True, contextReleased=True, supervisorExited=True, exitStatus=134,
            nativeGPU=dict(metalExecution='in-process', vendor=CARD[0], device=CARD[1], dedicated=True, ownerExit=0, titlePID=GUEST))))
        (run.root/'stderr.log').write_text(run.admission)
        (run.root/'game.log').write_text(run.log)
        (run.root/'timer.log').write_text(f'game {GUEST} host 7 ready {HOST} start 1\n')
        (run.root/'run.json').write_text(json.dumps(dict(mode='benchmark', card='1002:687f')))
        (run.root/'benchmark.json').write_text(json.dumps(dict(summary=dict(renderer_errors=0, present_calls=9))))
        verify = runpy.run_path(str(HERE/'lab'))['verify_benchmark_route']
        for kept in ('of the run itself', None):
            path = run.root/'route-evidence.json'
            path.write_text(kept) if kept else path.unlink()
            with quiet() as text:
                verify(run.root, True)
            self.assertIn('Verified in-process route', text.getvalue())
            self.assertEqual(path.read_text() if path.exists() else None, kept)

    def test_the_library_signs_the_trace_however_the_title_ends(self):
        """The real stamp in a small program. Two of 37 finished benchmarks ended with a memory fault in their exit."""
        embedding = next(p for p in (HERE/'NativeEmbedding', HERE.parents[1]/'NativeEmbedding') if p.is_dir())
        library = self.folder/'stamp.dylib'
        sp.run(['/usr/bin/clang', '-arch', 'arm64', '-dynamiclib', '-I', embedding, HERE/'Stamp.c', '-o', library], check=True)
        program = compiled(self.folder, 'ends', '#include <signal.h>\n#include <stdlib.h>\n#include <unistd.h>\n'
                           'int main(int n, char **v) { int how = atoi(v[1]); if (how) raise(how); _exit(0); }')
        for how in (0, 6, 9, 11):
            raw = self.folder/f'raw{how}'
            raw.mkdir(mode=0o700)
            title = sp.Popen([program, str(how)], env=dict(READY_NATIVE_PROFILE_DIR=str(raw), DYLD_INSERT_LIBRARIES=str(library)))
            self.assertEqual(title.wait(), -how)
            rows = list(struct.iter_unpack('<8Q', (raw/f'lab-{title.pid}.rnp').read_bytes()))
            self.assertEqual([r[0] for r in rows], [50, 92], f'signal {how}')
            self.assertEqual(rows[1][3:7], (title.pid, 8, 0, 0))

    def test_the_test_build_has_to_close_too(self):
        """On the Mac's own GPU, only a title that was told to leave abruptly may leave no closing account."""
        keeper = dict(pid=GUEST, host=HOST)
        for closed in (True, False):
            run = self.fresh()
            run.log = '\n'.join(run.log.replace('vendor=1002 device=687f mode=2', 'vendor=106b device=0000 mode=0').splitlines()[1:2+closed])+'\n'
            with contextlib.suppress(RuntimeError):
                run.check()      # Writes the files of the run. A card's evidence it is not.
            inprocess.development_evidence(run.root, keeper, run.log, abrupt=True)
            if closed:
                inprocess.development_evidence(run.root, keeper, run.log, abrupt=False)
            else:
                with self.assertRaisesRegex(RuntimeError, 'made no closing account'):
                    inprocess.development_evidence(run.root, keeper, run.log, abrupt=False)

    def test_keeper_and_library_must_agree(self):
        text = (f'keeper title={GUEST} host={HOST}\nkeeper title={GUEST} bound={GUEST} status=0 late=0 first=1 presents=9 pictures=9 readable=9 '
                'distinct=8 backwards=0 visible=0\n')
        self.assertEqual(inprocess.keeper_evidence(text)['pid'], GUEST)
        for old, new in ((f'bound={GUEST}', 'bound=0'), ('late=0', 'late=1'), ('visible=0', 'visible=1'), (f'keeper title={GUEST} host', f'keeper title={GUEST+1} host')):
            with self.assertRaises(RuntimeError):
                inprocess.keeper_evidence(text.replace(old, new))


# Stand-ins for the service and its envoy. They speak as Service.c and Join.c do, and do nothing else.
SERVICE = '''#!{python} -B
import json, os, sys
assert sys.argv[1] == '--gpu-service'
open('service-env.json', 'w').write(json.dumps(dict(os.environ)))
os.write(1, b'a line of a driver that is not text \\xff\\n')
print('RK_SERVICE ready', flush=True)
sys.stdin.read()
print('RK_DEVICE_DONE owner_empty=1 status=0', flush=True)
'''
ENVOY = '''#!{python} -B
import json, os, sys, time
assert sys.argv[1] == '--join' and sys.argv[3] == 'title' and len(sys.argv[5]) == 40
open('envoy.json', 'w').write(json.dumps(sys.argv[2:]))
{body}
'''
OPENED = '''
print('RK_TITLE door='+os.path.dirname(sys.argv[2])+'/p1', flush=True)
while not os.path.exists('gone'):
    time.sleep(.01)
pid = open('gone').read()
print('RK_TITLE admitted='+pid+'\\nRK_TITLE ended='+pid, flush=True)
'''
KEEPER = '''#!{python} -B
import json, os, sys
open('title-env.json', 'w').write(json.dumps(dict(os.environ)))
open('keeper.json', 'w').write(json.dumps(sys.argv[1:]))
print('keeper title=%d host=%d' % (os.getpid(), os.getppid()))
open('gone.next', 'w').write(str(os.getpid()))
os.rename('gone.next', 'gone')
sys.exit({status})
'''
WATCH = '''#!{python} -B
import signal
print('watching', flush=True)
signal.pause()
'''


class Launch(AppCase):
    def prepare(self, body=OPENED, status=0):
        app = self.root/'Ready.app'
        shutil.copytree(self.source, app)
        run = self.root/'run'
        for sub in ('raw', 'sensors', 'cache', 'elf'):
            (run/sub).mkdir(parents=True)
        for file, text in ((app/'Contents/MacOS/ReadyEngine', SERVICE), (app/inprocess.OWNER, ENVOY.replace('{body}', body)),
                           (self.root/'Build/title-keeper', KEEPER.replace('{status}', str(status))), (self.root/'Build/processes', WATCH)):
            file.unlink(missing_ok=True)
            file.write_text(text.replace('{python}', sys.executable))
            file.chmod(0o755)
        title = compiled(self.root/'parts', 'ReadyTitleTest', 'int main(void){return 0;}')
        return app, run, title

    def start(self, *made, **options):
        app, run, title = made
        os.environ.setdefault('TMPDIR', '/private/tmp/')
        before = set(Path('/private/tmp').glob('ready-lab.*'))
        try:
            return inprocess.run_title(app, run, 'amd', 77, 'flow', ['--frames', '5'], '/cache/manifest-x.txt', extra={'READY_NATIVE_TWIN': '1'},
                                       program=title, limit=20, **options)
        finally:
            self.assertEqual(before, set(Path('/private/tmp').glob('ready-lab.*')), 'the folder of the socket was left')

    def test_service_door_and_title_in_order(self):
        made = self.prepare()
        app, run, title = made
        self.assertEqual(self.start(*made, pyrowave=True), 0)
        env = json.loads((run/'title-env.json').read_text())
        # Contract C5, to the letter.
        expected = dict(READY_NATIVE_LOCAL='1', READY_NATIVE_LOCAL_LIBRARY=str(app/'Contents/Frameworks/ReadyNativeLocal.dylib'),
                        READY_SHARED_OWNER=str(app/'Contents/Helpers/ReadyGPUOwner'), READY_SHARED_GPU='1002:687f', READY_SHARED_ROLE='game', READY_SHARED_QUIET='1',
                        READY_AMD_ICD=str(app/'Contents/Resources/Engine/linux/amd/libvulkan_radeon.so'), READY_ELF_AOT_MANIFEST='/cache/manifest-x.txt',
                        READY_NATIVE_GPU_PYROWAVE='1', MESA_SHADER_CACHE_DISABLE='true', READY_NATIVE_PROFILE_DIR=str(run/'raw'), READY_NATIVE_TWIN='1')
        self.assertEqual({k: env.get(k) for k in expected}, expected)
        self.assertNotIn('READY_NATIVE_GPU_FD', env)
        address, _, executable, code = json.loads((run/'envoy.json').read_text())
        self.assertEqual(env['READY_SHARED_DOOR'], str(Path(address).parent/'p1'))
        self.assertEqual((executable, code), (str(title), common.cdhash(title)))
        self.assertEqual(json.loads((run/'service-env.json').read_text())['READY_LINUX_GPU_PCI_ID'], '77')
        self.assertEqual(json.loads((run/'keeper.json').read_text())[-3:], [str(title), '--frames', '5'])
        self.assertIn('RK_TITLE ended=', (run/'door.log').read_text())
        self.assertIn('owner_empty=1', (run/'service.log').read_text())

    def card_command(self, client='window', arguments=(), change=lambda run: None, keeper='', status=0):
        """`lab vega --in-process` around a launch whose files are written here."""
        lab = runpy.run_path(str(HERE/'lab'))
        app = self.root/'Ready.app'
        shutil.copytree(self.source, app)
        (app/'Contents/Frameworks/ReadyPyrowave.dylib').write_bytes(b'stand-in decoder')
        (self.root/'local.json').write_text(json.dumps(dict(app=str(self.source), q=str(self.root/'local.json'))))
        (self.root/'Results').mkdir()
        inprocess.aot_folder().mkdir(parents=True)
        (inprocess.aot_folder()/'figures.json').write_text(json.dumps(dict(amd=dict(manifest='/cache/manifest-x.txt'))))
        compiled(self.root/'Build', 'libReadyHostedGame.dylib', 'int x;', '-dynamiclib')
        (self.root/'Build/sensors').write_text('#!/bin/sh\n')
        (self.root/'Build/sensors').chmod(0o755)

        def launch(app, run, vendor, registry, client, arguments, manifest, **options):
            self.options, made = options, Run(self.root/'made')
            change(made)
            for name, data in made.rows.items():
                (run/f'raw/{name}.rnp').write_bytes(data)
            (run/'processes').mkdir()
            made.write_processes(run/'processes')
            (run/'title.log').write_text(f'keeper title={GUEST} host={HOST}\n'+made.log+keeper.format(GUEST=GUEST))
            (run/'door.log').write_text(made.admission)
            (run/'owner.log').write_text('')
            (run/'service.log').write_text('RK_SERVICE ready\nRK_DEVICE_DONE owner_empty=1 status=0\n')
            return status
        (self.root/'made').mkdir()
        os.environ.setdefault('TMPDIR', '/private/tmp/')
        changes = dict(ROOT=self.root, build=lambda *_: None, check_local_idle=lambda *_: None, state=lambda *_: (0, 0), pci_registry_id=lambda *_: 7)
        with patch.dict(lab['offscreen_title'].__globals__, changes), patch.object(inprocess, 'staged_app', lambda: app), \
                patch.object(inprocess, 'preflight', lambda *_, **k: []), patch.object(inprocess, 'run_title', launch), \
                patch.object(inprocess, 'receipt', lambda: dict(parts={})), quiet() as text:
            lab['offscreen_title']('amd', client, list(arguments), False, {'READY_NATIVE_TWIN': '1'})
        return text.getvalue()

    WINDOW = 'keeper title={GUEST} bound={GUEST} status=0 late=0 first=1 presents=9 pictures=9 readable=9 distinct=8 backwards=0 visible=0\n'

    def test_a_title_on_a_card_passes_with_all_its_evidence(self):
        text = self.card_command(keeper=self.WINDOW)
        self.assertTrue(self.options['pyrowave'], 'the window title was started without a way back for its pictures')
        self.assertIn('8 different pictures reached the host', text)
        self.assertIn("Drawn in the title's own process", text)

    def test_a_title_on_a_card_fails_without_its_closing_account_or_with_broken_pictures(self):
        def abrupt(run):
            run.log = '\n'.join(run.log.splitlines()[:2])+'\n'
        with self.assertRaisesRegex(RuntimeError, 'made no closing account'):
            self.card_command(keeper=self.WINDOW, change=abrupt)

    def test_a_title_on_a_card_may_leave_without_closing_if_it_was_told_to(self):
        def abrupt(run):
            run.log = '\n'.join(run.log.splitlines()[:2])+'\n'
        self.assertIn('without a closing account', self.card_command(arguments=['--abrupt'], keeper=self.WINDOW, change=abrupt))

    def test_broken_pictures_are_refused(self):
        with self.assertRaisesRegex(RuntimeError, 'carried a whole number'):
            self.card_command(keeper=self.WINDOW.replace('readable=9', 'readable=7'))

    def test_no_title_without_a_door(self):
        made = self.prepare("print('RK_TITLE refused=3', flush=True)\nsys.exit(69)")
        with self.assertRaisesRegex(RuntimeError, 'opened no door'):
            self.start(*made)
        self.assertFalse((made[1]/'title-env.json').exists(), 'the title was started all the same')

    def test_an_envoy_that_fails_is_reported(self):
        made = self.prepare(OPENED+'sys.exit(70)')
        with self.assertRaisesRegex(RuntimeError, 'envoy of the title ended with 70'):
            self.start(*made)

    def test_a_slow_service_is_left_alone(self):
        """It holds the card. No signal may reach it, also when it takes longer than the lab waits."""
        made = self.prepare()
        engine = made[0]/'Contents/MacOS/ReadyEngine'
        engine.write_text(engine.read_text().replace('import json, os, sys\n', 'import json, os, signal, sys, time\n'
            'for number in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):\n    signal.signal(number, lambda *_: open("signalled", "w").close())\n', 1)
            .replace("sys.stdin.read()\n", "sys.stdin.read()\ntime.sleep(1.5)\n", 1)+"open('released', 'w').close()\n")
        with patch.object(inprocess, 'SERVICE_END', .3), self.assertRaisesRegex(RuntimeError, r'The GPU service, process \d+, is still closing after 0.3 s and was left alone'):
            self.start(*made)
        for _ in range(100):
            if (made[1]/'released').exists():
                break
            time.sleep(.05)
        self.assertTrue((made[1]/'released').exists(), 'the service could not finish')
        self.assertFalse((made[1]/'signalled').exists())

    def test_nvidia_gets_its_caches_and_its_driver(self):
        app, run, _ = self.prepare()
        env = inprocess.title_environment(app, run, 'nvidia', '/door', '/manifest')
        self.assertTrue(env['READY_NVIDIA_ICD'].endswith('/libEGL_nvidia.so.1.2'))
        self.assertEqual(env['READY_ELF_CACHE_HOME'], env['READY_ELF_HOST_DIRS'])
        self.assertNotIn('READY_AMD_ICD', env)
        with self.assertRaisesRegex(RuntimeError, 'exclude each other'):
            inprocess.title_environment(app, run, 'nvidia', '/door', '/manifest', {'READY_NATIVE_GPU_FD': '3'})


SIMULATED = '''#!{python} -B
# Stand-in for the launcher's side of one benchmark: what the title, its renderer and Ready would have written.
import json, os, re, struct, sys, time
from pathlib import Path
route, run, library, results = sys.argv[1], *map(Path, sys.argv[2:5])
def row(kind, start, a=0, b=0, c=0, d=0, thread=1, length=100):
    return struct.pack('<8Q', kind, start, start+length, a, b, c, d, thread)
while not (found := re.search(r'^game (\\d+) host \\d+ ready (\\d+) ', (run/'timer.log').read_text(), re.M)):
    time.sleep(.02)
game, ready = map(int, found.groups())
now = time.clock_gettime_ns(time.CLOCK_UPTIME_RAW)
inside, other = route == 'in-process', int(os.environ.get('SIM_RENDERER', '0'))
renderer = game if inside else other
moments = [now+i*10000000 for i in range(100)]
raw = run/'raw'
(raw/f'lab-{{game}}.rnp').write_bytes(row(50, now, 3, 1, 1, 16384, length=0)+row(92, now, game, 8, length=0))
(raw/f'metal-{{game}}.rnp').write_bytes(b''.join(row(18, t)+row(15, t, 5, 640, i+1, 1) for i, t in enumerate(moments)))
(raw/f'transport-{{game}}.rnp').write_bytes(row(22, now, 2 if inside else 1, 1, 1, 0, length=0)+b''.join(row(20, t, 12, 80, 2)+row(28, t, 1, i+1) for i, t in enumerate(moments)))
(raw/f'renderer-{{renderer}}.rnp').write_bytes(b''.join(row(31, t) for t in [*moments, now+60000000000])
    + b''.join(row(21, t, 12, 80, 0, 1) for t in moments if os.environ['SIM_REFUSED'] == '1'))
if inside:
    (raw/f'renderer-{{renderer}}.rnp-incomplete').touch()
(run/'stderr.log').write_text('READY_NATIVE_TITLE door=/x\\nREADY_NATIVE_TITLE admitted=%d\\nREADY_NATIVE_TITLE ended=%d\\n' % (game, game) if inside else
                              'READY_NATIVE_METAL adapter=1002:687f driver=3\\nREADY_NATIVE_METAL PyroWave 1920x1080\\n')
session = library/'Sessions/AAAA'
session.mkdir(parents=True)
(library/'Logs').mkdir()
(library/'Logs/session-AAAA.log').write_text('READY_NATIVE_METAL adapter=1002:687f driver=3\\nREADY_NATIVE_METAL PyroWave 1920x1080\\n'
    'READY_NATIVE_ROUTE v=1 phase=open pid=%d vendor=1002 device=687f mode=2 abi=1\\nlibc++abi: terminating\\n' % game if inside else 'title\\n')
(session/'session-result.json').write_text(json.dumps(dict(schema=1, hosted=True, gameStarted=True, contextReleased=True, supervisorExited=True, exitStatus=134,
    nativeGPU=dict(metalExecution='in-process' if inside else 'renderer-process', vendor=0x1002, device=0x687f, dedicated=True, ownerExit=0,
                   **(dict(titlePID=game) if inside else {{}})))))
time.sleep(1.2)
(results/'benchmark_1').mkdir(parents=True)
(results/'benchmark_1/frames.csv').write_text('n,ms\\n'+''.join(f'{{i}},20\\n' for i in range(40)))
(results/'benchmark_1/summary.json').write_text(json.dumps(dict(Data=dict(averageFps=50.0, minFps=1.0, maxFps=2.0, time=0.8, frameNumber=40, presetName='Low'))))
'''


class Benchmark(AppCase):
    """The whole command with the real timer and the real watches. The game, Ready, the owner and what they write are stand-ins."""
    SETTINGS = '{"data": [{"group_name": "/graphics", "options": [{"name": "Crowd", "value": "Low", "values": ["Low", "High"], "index": 0}]}]}'

    def snapshot(self):
        """The settings of a menu snapshot for the run, written and taken back by benchmark_settings itself."""
        import benchmark_settings
        profile = benchmark_settings.Profile.__new__(benchmark_settings.Profile)
        profile.live, profile.captured = self.live, json.loads(self.SETTINGS.replace('"value": "Low"', '"value": "High"'))
        return profile

    def command(self, route, changed=(), broken=None, snapshot=False):
        """`broken`: the step that fails. Whatever it is, the title's settings must be there again."""
        lab = runpy.run_path(str(HERE/'lab'))
        build, library, preferences = self.root/'Build', self.root/'state/test-library', self.root/'preferences'
        telemetry = next(p for p in (HERE/'Sources/ReadyTelemetry', HERE.parents[1]/'Sources/ReadyTelemetry') if p.is_dir())
        for name, extra in (('Timer', ()), ('Processes', ('-std=gnu17', )), ('TimerSimulation', ()), ('Sensors', ('-std=gnu17', f'-I{telemetry}/include', telemetry/'ReadyTelemetry.c'))):
            inprocess.sp.run(['/usr/bin/clang', '-arch', 'arm64', '-O2', HERE/f'{name}.c', *extra, '-o', build/name.lower()], check=True)
        app, game = self.root/'app/Ready.app', self.root/'games/macOS'
        title = game/'Cyberpunk2077.app/Contents/MacOS/Cyberpunk2077'
        shutil.copytree(self.source, app)
        shutil.copy2(app/'Contents/Frameworks/ReadyGPUOwner.dylib', app/'Contents/Frameworks/ReadyNativeLocal.dylib')
        shutil.copy2(app/'Contents/Frameworks/ReadyGPUOwner.dylib', app/'Contents/MacOS/ReadyNativeGPU')
        (app/'Contents/Info.plist').write_bytes(plistlib.dumps(dict(CFBundleIdentifier='app.ready.inprocess')))
        # The lab still holds the session host of the other route's app.
        (build/'ReadySessionHost').write_text('of another app')
        for place in (app/'Contents/MacOS/ReadyEngine', title, app/'Contents/Resources/ReadySupport/Build/ReadySessionHost'):
            place.parent.mkdir(parents=True, exist_ok=True)
            place.unlink(missing_ok=True)
            shutil.copy2(build/'timersimulation', place)
        shutil.copy2(app/'Contents/Frameworks/ReadyGPUOwner.dylib', build/'libReadyHostedGame.dylib')
        for name in ('LocalReading', ):
            (build/name).write_text('#!/bin/sh\n')
            (build/name).chmod(0o755)
        for folder in (library, preferences, self.root/'Results', self.root/'reference'):
            folder.mkdir(parents=True)
        for file in (preferences/'UserSettings.json', self.root/'reference/config.json'):
            file.write_text(self.SETTINGS)
        self.live = preferences/'UserSettings.json'
        if broken == 'watch':
            (build/'processes').write_text('#!/bin/sh\nexit 1\n')
        (self.root/'state/benchmark-route.json').write_text(json.dumps(dict(game='local:1', root=str(library), key='nativeGPU.x.local:1')))
        (self.root/'local.json').write_text(json.dumps(dict(app=str(app), q=str(build/'LocalReading'), cp=str(self.root/'state'), cp_game=str(game),
                                                            cp_user=str(preferences), reference=str(self.root/'reference'))))
        (self.root/'simulated').write_text(SIMULATED.format(python=sys.executable))
        waiting = compiled(self.root/'parts', 'waiting', '#include <unistd.h>\nint main(void){sleep(60);return 0;}')
        started, real = [], inprocess.sp.run
        if snapshot:
            import benchmark_settings
            (self.root/'benchmark-profiles.json').touch()
            load = patch.object(benchmark_settings, 'load', lambda *_: self.snapshot())
            load.start()
            self.addCleanup(load.stop)

        def program(name, *arguments):
            place = app/name
            place.unlink(missing_ok=True)
            shutil.copy2(waiting, place)
            process = sp.Popen([str(place), *arguments])
            started.append(process)
            return process

        def run(command, *args, **kw):
            if command[0] == '/usr/bin/pgrep':
                return sp.CompletedProcess(command, 1)
            if command[0] != '/usr/bin/open':
                return real(command, *args, **kw)
            self.during = json.loads(self.live.read_text())['data'][0]['options'][0]['value']
            env = dict(item.split('=', 1) for flag, item in zip(command, command[1:]) if flag == '--env')
            self.launched = env
            raw = Path(env['READY_NATIVE_PROFILE_DIR'])
            self.run_folder = raw.parent
            env = dict(os.environ, **env, SIM_HOST=str(build/'ReadySessionHost'), SIM_GAME=str(title), SIM_TRACES=str(raw), SIM_LIFE_MS='1700', SIM_DELAY_MS='50',
                       SIM_REFUSED=str(int(broken == 'refused')))
            if route == 'separate':
                env['SIM_RENDERER'] = str(program('Contents/MacOS/ReadyNativeGPU').pid)
            started.append(sp.Popen([app/'Contents/MacOS/ReadyEngine'], env=env))
            started.append(sp.Popen([sys.executable, '-B', self.root/'simulated', route, self.run_folder, library, preferences/'benchmarkResults'], env=env))
            if broken == 'open':        # It says that it failed, and the app comes all the same.
                raise sp.CalledProcessError(1, command)
            return sp.CompletedProcess(command, 0)

        def no_card(*_):
            if started[1:] and broken == 'bus':
                raise RuntimeError('The requested adapter was not uniquely enumerated')
            return 0, int(bool(started[1:]) and broken == 'quarantine')
        program('Contents/Helpers/ReadyGPUOwner', '--service')
        (inprocess.aot_folder()).mkdir(parents=True)
        (inprocess.aot_folder()/'figures.json').write_text(json.dumps(dict(amd=dict(libraries=1, translated=0, prepare_ms=4.0, modules=[
            dict(patched=5, thread_pointers=1, sequences_bytes=64)]))))
        changes = dict(ROOT=self.root, build=lambda *_: None, check_idle=lambda *_: None, state=no_card, pci_registry_id=lambda *_: 7, close_library=lambda *_: None,
                       benchmark_application=lambda *_: app)
        warmed = []
        collect = lab['collect_session']

        def collect_session(*arguments):
            # The simulation also writes rows that the timer must pass over. No real trace has them.
            for path in (self.run_folder/'raw').glob('host-*.rnp'):
                rows = [x for x in struct.iter_unpack('<8Q', path.read_bytes()) if 0 < x[1] <= x[2]]
                path.write_bytes(b''.join(struct.pack('<8Q', *x[:3], i+1, *x[4:]) for i, x in enumerate(rows)))
            return collect(*arguments)
        changes['collect_session'] = collect_session
        try:
            with patch.dict(lab['cyberpunk'].__globals__, changes), patch.object(lab['sp'], 'run', run), \
                    patch.object(inprocess, 'receipt', lambda: dict(parts={})), patch.object(inprocess, 'warm_launcher', lambda *a: warmed.append(a)), quiet() as text:
                if broken in ('bus', 'quarantine'):
                    fast = patch.object(time, 'sleep', lambda _: None)
                    fast.start()
                    self.addCleanup(fast.stop)
                lab['cyberpunk'](False, True, extra=[('READY_NATIVE_TWIN', '1')], markers=['submit-clock'], in_process=route == 'in-process', changed=changed)
        finally:
            self.timers = sp.run(['/usr/bin/pgrep', '-f', str(build/'timer')], stdout=sp.PIPE, text=True).stdout.split()
            for process in started:
                process.kill()
                process.wait()
        self.assertEqual(len(warmed), route == 'in-process')
        return text.getvalue()

    def test_in_process(self):
        text = self.command('in-process')
        self.assertEqual(self.launched['READY_NATIVE_IN_PROCESS'], '1')
        self.assertEqual(self.launched['READY_PROJECT_ROOT'], str(self.root))
        self.assertIn("Drawn in the title's own process", text)
        self.assertIn('WARNING: the title ended with status 134', text)
        self.assertIn('the title ended without a closing account', text)
        self.assertIn('Per frame, 40 frames', text)
        document = json.loads((self.run_folder/'run.json').read_text())
        self.assertEqual((document['route'], document['markers']), ('in-process', ['submit-clock']))
        self.assertTrue(json.loads((self.run_folder/'benchmark.json').read_text())['streams']['renderer']['unfinished'])
        self.assertEqual(json.loads((self.run_folder/'route-evidence.json').read_text())['receipts']['completed'], 100)

    def test_requests_that_the_renderer_refused_fail_the_run(self):
        with self.assertRaisesRegex(RuntimeError, r'The renderer refused \d+ requests of the title in the measured interval'):
            self.command('in-process', broken='refused')
        self.assertTrue((self.run_folder/'frame-costs.json').is_file(), 'the files of the run are still made')

    def test_separate(self):
        text = self.command('separate')
        self.assertEqual(self.launched['READY_NATIVE_IN_PROCESS'], '0')
        self.assertIn('Benchmark guest transport shared ring', text)
        self.assertIn('Per frame, 40 frames in 0.8 s, separate renderer', text)
        self.assertTrue((self.run_folder/'session-result.json').is_file())
        self.assertEqual(common.digest(self.root/'Build/ReadySessionHost'), common.digest(self.root/'app/Ready.app'/inprocess.SESSION))
        # The same run is never accepted for the other route.
        with self.assertRaises(RuntimeError):
            inprocess.benchmark_evidence(self.run_folder, *[int(x) for x in re.search(r'game (\d+) host \d+ ready (\d+)', (self.run_folder/'timer.log').read_text()).groups()], CARD)

    def test_settings_come_back_after_every_failure(self):
        for broken, reason in (('watch', 'process watch did not start'), ('open', 'open'), ('quarantine', 'Wait for the owner to release the GPU'),
                               ('bus', 'not uniquely enumerated')):
            for ways in (dict(changed=[('Crowd', 'High')]), dict(snapshot=True)):
                with self.subTest(broken, **ways):
                    self.setUp()
                    try:
                        with self.assertRaisesRegex((RuntimeError, sp.CalledProcessError), reason):
                            self.command('in-process', broken=broken, **ways)
                        self.assertEqual(self.live.read_text(), self.SETTINGS)
                        self.assertEqual(self.timers, [], 'a timer was left that would stop the next game')
                        if broken != 'watch':
                            self.assertEqual(self.during, 'High')
                    finally:
                        self.doCleanups()


if __name__ == '__main__':
    unittest.main(warnings='ignore')  # Programs that end with the command leave their pipes to it.

# SPDX-License-Identifier: GPL-3.0-only
"""The in-process route in the laboratory: its private app, what must be true before a game starts,
a title started through the service's door, and the evidence of where the title was drawn.

The parts come from this lab's sources. A part whose source is not there is a "missing component",
never something else in its place.
"""
import csv
import ctypes
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess as sp
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

from common import (CARDS, LOCAL_MAIN, LOCAL_SEAL, card_id, cdhash, digest, driver_files, launcher_code, line_of,
                    load_commands, local_file, require, sign, signing_identity)

ROOT = Path(__file__).resolve().parent
FRAMEWORKS, HELPERS = 'Contents/Frameworks/', 'Contents/Helpers/'
RENDERER, CLIENT = FRAMEWORKS+'ReadyNativeLocal.dylib', FRAMEWORKS+'ReadyModernGPUClient.dylib'
TRANSLATOR, OWNER = HELPERS+'ready-elf-aot', HELPERS+'ReadyGPUOwner'
OWNER_BACKEND = FRAMEWORKS+'ReadyGPUOwner.dylib'
HOST = FRAMEWORKS+'libReadyLauncherUI.dylib'
SESSION = 'Contents/Resources/ReadySupport/Build/ReadySessionHost'
NOTICES = 'Contents/Resources/ReadyNativeGPU-Licenses.txt'
# Every part of the private app that can differ from the development app.
PLACES = dict(renderer=RENDERER, client=CLIENT, translator=TRANSLATOR, owner=OWNER, backend=OWNER_BACKEND,
              host=HOST, session=SESSION)
SHIM = 'Build/libReadyHostedGame.dylib'      # READY_PROJECT_ROOT points to this lab: the library is not sealed in the app.
SWITCH = b'os_set_custom_x18_abi_enabled'    # Ruled out on this route: see Docs/NATIVE_GAMES.md.
TITLES = {'flow': 'Flow', 'descriptors': 'Descriptors', 'heap': 'Heap', 'window': 'Window'}
AOT_KEY, AOT_MAGIC = 508, 0x544f4152


class Missing(RuntimeError):
    """A part of the route that this lab's sources do not have."""


# ---- The parts and their sources ----------------------------------------------------------------

def settings():
    config = json.loads((ROOT/'local.json').read_text())
    config.setdefault('engine', str(Path(config['sdk']).parent) if config.get('sdk') else '')
    return config


def fingerprint(*places, skip=()):
    """One digest of the contents of files and folders. Times do not count: a copy is the same source."""
    import hashlib
    total = hashlib.sha256()
    files = []
    for place in places:
        place = ROOT/place
        if place.is_file():
            files.append(place)
        elif place.is_dir():
            files += [p for p in place.rglob('*') if p.is_file() and not any(part in skip or part.startswith('.') for part in p.relative_to(place).parts)]
    for path in sorted(files):
        total.update(str(path.relative_to(ROOT)).encode()+b'\0'+bytes.fromhex(digest(path)))
    return total.hexdigest()


SCRATCH = ('target', '__pycache__', 'tests')
HOST_HEADERS = ('Engine/Host/DirectVulkan', 'Sources/ReadyTelemetry')
SOURCES = dict(
    renderer=(('Engine/NativeGames', 'NativeEmbedding', *HOST_HEADERS), (*SCRATCH, 'aot')),
    client=(('Engine/Backend', 'Engine/Kernel/host-include', *HOST_HEADERS), ('target', '__pycache__')),
    translator=(('Engine/NativeGames/aot', ), ('target', '__pycache__', 'tests')),
    owner=(('Engine/Backend', 'Engine/Host', 'Sources/ReadyTelemetry'), ('target', '__pycache__')),
    session=(('SessionHost', ), ()),
)


def rust_environment(folder):
    config = settings()
    native = Path.home()/'.rustup/toolchains/stable-aarch64-apple-darwin/bin'
    require((native/'cargo').is_file(), 'Install the stable Rust toolchain with rustup')
    return dict(os.environ, PATH=str(native)+os.pathsep+os.environ['PATH'], RUSTC=str(native/'rustc'),
                READY_METAL2VULKAN_SOURCE=config.get('translator', ''), CARGO_NET_OFFLINE='true', CARGO_HOME=config['cargo'],
                CARGO_TARGET_DIR=str(folder/'target'), CARGO_PROFILE_RELEASE_STRIP='none', CARGO_BUILD_JOBS='3',
                MACOSX_DEPLOYMENT_TARGET='11.0')


def run_build(name, command, **options):
    """Run one build with its output in a file: two builds at once would mix theirs."""
    log = ROOT/'RendererLocal'/(name+'.log')
    with log.open('ab') as out:
        done = sp.run([str(x) for x in command], stdout=out, stderr=sp.STDOUT, **options)
    if done.returncode:
        tail = [x for x in log.read_text(errors='replace').splitlines() if x.strip()][-25:]
        raise RuntimeError(f'The build of {name} failed, see {log}\n'+'\n'.join(tail))


def build_renderer(folder):
    config = settings()
    recipe = ROOT/'Engine/NativeGames/build.py'
    if 'ReadyNativeLocal.dylib' not in recipe.read_text():
        raise Missing('Engine/NativeGames/build.py does not build ReadyNativeLocal.dylib')
    sdk = Path(config['sdk'])
    run_build('renderer', [sys.executable, '-B', recipe, '--output', folder, '--vulkan', sdk, '--pyrowave', sdk.parent/'pyrowave'],
              env=rust_environment(folder))
    return folder/'ReadyNativeLocal.dylib'


def shared_recipe():
    return ROOT/'Engine/Backend/SharedLKL/build.py'


def build_client(folder):
    config = settings()
    if 'READY_ELF_AOT' not in shared_recipe().read_text():
        raise Missing('Engine/Backend/SharedLKL/build.py does not build the client library for translated drivers')
    archive = ['--nv-archive', config['nv_archive']] if config.get('nv_archive') else []
    run_build('client', [sys.executable, '-B', shared_recipe(), '--modern-client-only', '--engine-build', config['engine'],
                         '--output', folder, *archive])
    return folder/'ReadyModernGPUClient.dylib'


def build_translator(folder):
    crate = ROOT/'Engine/NativeGames/aot'
    if not (crate/'Cargo.toml').is_file():
        raise Missing('Engine/NativeGames/aot, the source of ready-elf-aot')
    env = rust_environment(folder)
    env['CARGO_BUILD_JOBS'] = '1'
    run_build('translator', ['cargo', 'build', '--release', '--locked'], cwd=crate, env=env)
    return folder/'target/release/ready-elf-aot'


def build_owner(folder):
    """The owner's executable: the service, its joins and the title's door. The backend library stays."""
    config = settings()
    if b'"title"' not in (ROOT/'Engine/Backend/SharedLKL/Join.c').read_bytes():
        raise Missing('Engine/Backend/SharedLKL has no door for a title')
    out = Path(config['engine'])
    script = ("import runpy,sys\nfrom pathlib import Path\nrecipe=runpy.run_path(sys.argv[1])\n"
              "out,folder=Path(sys.argv[2]),Path(sys.argv[3])\n"
              "recipe['ioctl_headers'](out/'nvidia/source',sys.argv[4] or None,folder/'uapi')\n"
              "product=folder/recipe['OWNER']\n"
              "recipe['clang']('-arch','arm64',*recipe['owner_arguments'](out,folder/'uapi'),'-o',product)\n"
              "recipe['sign'](product,recipe['OWNER_RIGHTS'])\n")
    shutil.rmtree(folder/'uapi', ignore_errors=True)
    run_build('owner', [sys.executable, '-B', '-c', script, shared_recipe(), out, folder, config.get('nv_archive', '')],
              env=dict(os.environ, PYTHONPATH=str(shared_recipe().parent)))
    return folder/'ReadyGPUOwner'


def build_session(folder):
    """The program that starts a title and keeps its installation. The same line as Scripts/build_session_host.sh."""
    if b'--native-title' not in (ROOT/'SessionHost/ReadySessionHost.c').read_bytes():
        raise Missing('SessionHost/ReadySessionHost.c does not start a title for this route')
    product = folder/'ReadySessionHost'
    run_build('session', ['xcrun', 'clang', '-std=c11', '-D_DARWIN_C_SOURCE', '-Wall', '-Wextra', '-Werror', '-O2', '-g', '-arch', 'arm64',
                          '-mmacosx-version-min=14.0', ROOT/'SessionHost/ReadySessionHost.c', ROOT/'SessionHost/InstallationLease.c', '-o', product])
    sign('-', product)
    return product


BUILDERS = dict(renderer=build_renderer, client=build_client, translator=build_translator, owner=build_owner, session=build_session)
# What the owner's library and the clients say to each other. The app has the sources it was built from.
PROTOCOL = ('Control.c', 'Control.h', 'ExportReserve.c', 'RangeGrant.c', 'Window.c', 'Pages.c', 'Ring.h', 'Channel.h', 'EventPage.h',
            'Registers.h', 'Version.h', 'Managed.h', 'ScanoutOwner.c', 'Scanout.c')


def protocol_changes(source):
    """Files of the backend's protocol that differ from those the development app was built from."""
    packed = source/'Contents/Resources/ReadySupport/Engine/Backend/SharedLKL'
    mine = ROOT/'Engine/Backend/SharedLKL'
    names = {*PROTOCOL, *(p.name for p in mine.glob('NV*.inc')), *(p.name for p in mine.glob('NV*.h')), 'AMDSession.inc', 'AMDRequests.h'}
    return sorted(n for n in names if (mine/n).is_file() != (packed/n).is_file() or
                  (mine/n).is_file() and digest(mine/n) != digest(packed/n))


def record_file():
    return ROOT/'RendererLocal/parts.json'


def build_parts(given, stand_ins):
    """Build the parts whose sources changed. Returns {part: {product, digest, stand_in}} and what was built."""
    work = ROOT/'RendererLocal'
    work.mkdir(mode=0o700, exist_ok=True)
    known = json.loads(record_file().read_text()) if record_file().is_file() else {}
    parts, built, missing = {}, {}, []
    lock = threading.Lock()

    def take(name, file, stand_in, inputs):
        parts[name] = dict(product=str(file), digest=digest(file), stand_in=stand_in, inputs=inputs)

    def one(name):
        places, skip = SOURCES[name]
        inputs = fingerprint(*places, skip=skip)
        old = known.get(name, {})
        if old.get('inputs') == inputs and not old.get('stand_in') and Path(old['product']).is_file() and digest(Path(old['product'])) == old['digest']:
            parts[name] = old
            return
        folder = work/name.capitalize()
        folder.mkdir(mode=0o700, exist_ok=True)
        (work/(name+'.log')).unlink(missing_ok=True)
        began = time.monotonic()
        try:
            product = BUILDERS[name](folder)
        except Missing as error:
            with lock:
                missing.append(f'{name}: {error}')
            return
        require(product.is_file() and not product.is_symlink(), f'The build of {name} left no product')
        take(name, product, False, inputs)
        built[name] = time.monotonic()-began

    def several(names):
        for name in names:
            if name in stand_ins:
                take(name, stand_ins[name], True, None)
            else:
                one(name)

    # Two at a time: cargo has three jobs for the renderer, the small ones follow each other beside it.
    with ThreadPoolExecutor(2) as pool:
        waiting = [pool.submit(several, names) for names in (['renderer'], ['translator', 'client', 'owner', 'session'])]
    # What was built stays built, also when another part is missing or does not compile.
    record_file().write_text(json.dumps({**known, **parts}, indent=1)+'\n')
    for done in waiting:
        done.result()
    for name in ('host', 'backend'):
        if name in given:
            kept = work/'Given'
            kept.mkdir(mode=0o700, exist_ok=True)
            shutil.copy2(given[name].resolve(strict=True), kept/Path(PLACES[name]).name)
            take(name, kept/Path(PLACES[name]).name, False, None)
        elif name in known and Path(known[name]['product']).is_file():
            parts[name] = known[name]
    if missing:
        raise Missing('missing component\n  '+'\n  '.join(sorted(missing)))
    check_parts(parts)
    record_file().write_text(json.dumps(parts, indent=1)+'\n')
    return parts, built


def exported(file):
    return set(sp.check_output(['/usr/bin/nm', '-gUj', file], text=True).split())


def check_parts(parts):
    """What the contracts say of each part, asked of the part itself."""
    for name, wanted in (('renderer', {'_ready_native_local_start', '_ready_native_local_stop'}),
                         ('client', {'_ready_direct_vulkan_acquire_backend_v1', '_ready_vulkan_modern_abi_v1'})):
        file = Path(parts[name]['product'])
        if lacking := wanted-exported(file):
            raise RuntimeError(f'{file.name} does not export '+', '.join(sorted(lacking)))
        require(SWITCH not in file.read_bytes(), f"{file.name} still names {SWITCH.decode()}: this route does not switch x18")
    require(b'RK_TITLE' in Path(parts['owner']['product']).read_bytes(), 'The owner has no door for a title')


# ---- The private app ----------------------------------------------------------------------------

def stage_root():
    parent = ROOT/'Runtime/InProcess'
    require(parent.resolve() == parent, 'In-process runtime must be in the private lab')
    return parent


def stage_folder():
    return stage_root()/'Modern'


def inventory(app):
    """Name, size and times of every file: any write since the last complete check changes it."""
    import hashlib
    found = []

    def walk(folder, prefix):
        with os.scandir(folder) as entries:
            for entry in entries:
                if entry.is_dir(follow_symlinks=False):
                    walk(entry.path, prefix+entry.name+'/')
                else:
                    info = entry.stat(follow_symlinks=False)
                    found.append(f'{prefix}{entry.name}\0{info.st_mode:o} {info.st_size} {info.st_mtime_ns} {info.st_ctime_ns} {info.st_ino}')
    walk(app, '')
    return hashlib.sha256('\n'.join(sorted(found)).encode()).hexdigest()


def sealed_slot(app):
    """The digest of the resource seal that the main executable's signature carries."""
    image = local_file(app, LOCAL_MAIN).read_bytes()
    at = next(struct.unpack_from('<I', image, offset+8)[0] for command, offset, _ in load_commands(image) if command == 0x1d)
    magic, _, count = struct.unpack_from('>3I', image, at)
    require(magic == 0xfade0cc0 and count < 64, 'Invalid launcher signature')
    for i in range(count):
        kind, offset = struct.unpack_from('>2I', image, at+12+8*i)
        magic, _, _, _, hashes, _, special = struct.unpack_from('>7I', image, at+offset)
        size, algorithm = struct.unpack_from('>2B', image, at+offset+36)
        if magic == 0xfade0c02 and (size, algorithm) == (32, 2):
            require(special >= 3, 'The launcher signature has no resource seal')
            place = at+offset+hashes-3*32
            return image[place:place+32].hex()
    raise RuntimeError('The launcher signature has no SHA-256 code directory')


def nested_hash(path):
    return bytes.fromhex(cdhash(path))


def check_seal(app, source, changed):
    """The seal of the private app names what the source's names, but for the parts that were put in.

    codesign has just read every file to write this seal. The source was checked whole, and the copy
    shares its blocks: so equal entries are equal files, and only the parts need another look.
    """
    sp.run(['codesign', '--verify', '--strict', '--ignore-resources', app], check=True)
    seal = local_file(app, LOCAL_SEAL)
    require(sealed_slot(app) == digest(seal), 'The launcher signature does not carry this resource seal')
    mine, original = (plistlib.loads(local_file(x, LOCAL_SEAL).read_bytes()) for x in (app, source))
    names = {place.removeprefix('Contents/') for place in changed}
    for table in ('files', 'files2'):
        a, b = ({k: v for k, v in x[table].items() if k not in names} for x in (mine, original))
        require(a == b, 'The private app differs from the development app outside its own parts')
    for place in changed:
        entry = mine['files2'].get(place.removeprefix('Contents/'))
        require(entry is not None and (entry.get('cdhash') == nested_hash(app/place) if 'cdhash' in entry
                                       else entry.get('hash2') == bytes.fromhex(digest(app/place))),
                f'The seal does not name the staged {Path(place).name}')
        sp.run(['codesign', '--verify', '--strict', app/place], check=True)


def checked_source(source, known):
    """The development app: whole the first time, then only that nobody has written in it since."""
    now = inventory(source)
    if known.get('source') != str(source) or known.get('inventory') != now:
        sp.run(['codesign', '--verify', '--deep', '--strict', source], check=True)
        require(inventory(source) == now, 'The development app changed while it was being checked')
    return dict(source=str(source), inventory=now, seal=digest(local_file(source, LOCAL_SEAL)), code=launcher_code(source))


def running_from(folder):
    """Processes that run a program of this folder now, by the kernel's list. A program that was started
    with another name in argv[0] is found too, which ps would miss."""
    libc = ctypes.CDLL(None)
    pids, path = (ctypes.c_int*16384)(), ctypes.create_string_buffer(4096)
    count = libc.proc_listallpids(pids, ctypes.sizeof(pids))
    require(0 < count < len(pids), 'The processes of this Mac could not be listed')
    start = os.fsencode(folder)+b'/'
    return [pid for pid in pids[:count] if pid > 0 and libc.proc_pidpath(pid, path, len(path)) > 0 and path.value.startswith(start)]


def check_unused(folder):
    """The app that is replaced is deleted: not from under a session, which could still hold the card."""
    if pids := running_from(folder):
        raise RuntimeError('The private app is running, process '+', '.join(map(str, pids))+'. Close that session, then make the app again')


def swap(a, b):
    """Exchange two folders of one volume in one step."""
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.renamex_np(os.fsencode(a), os.fsencode(b), 2):  # RENAME_SWAP
        raise OSError(ctypes.get_errno(), 'Could not publish the private app')


def receipt():
    path = stage_folder()/'receipt.json'
    return json.loads(path.read_text()) if path.is_file() else {}


def stage(given=None, stand_ins=None, prepare=True, quick=False):
    """Build what changed and publish it in a private, signed copy of the development app.

    The development app is only read. The published copy is never half written: a new one is made next
    to it, signed, checked, and takes its place in one step.

    The seal of the app covers more than 4 GB, and codesign reads all of it for every seal. `quick` signs and
    checks the changed parts and leaves the seal as it was: nothing on this route reads the entries of those
    parts, only that of the owner. The next stage without it seals the app again.
    """
    given, stand_ins, began = given or {}, stand_ins or {}, time.monotonic()
    source = Path(settings()['app']).resolve(strict=True)
    root, folder = stage_root(), stage_folder()
    require(source.name == 'Ready.app' and not source.is_relative_to(ROOT), 'Use a signed development app outside this lab as the source')
    require(not any(os.path.lexists(source/PLACES[name]) for name in ('renderer', 'client', 'translator')) or not stand_ins,
            'Stand-ins cannot be mixed with an app that has the parts of the route')
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    require(source.stat().st_dev == root.stat().st_dev, 'Use an APFS lab on the same volume')
    if changed := [] if 'backend' in given else protocol_changes(source):
        print('WARNING: the owner library in this app was built from other sources of '+', '.join(changed)+
              '. Build the three parts of SharedLKL and give them with --owner-library')
    with ThreadPoolExecutor(2) as pool:
        tools = pool.submit(lambda: sp.run(['/usr/bin/make', '-s', '-j2', 'shim', 'titles', 'Build/title-keeper', 'Build/processes', 'Build/sensors'],
                                           cwd=ROOT, check=True))
        parts, built = build_parts(given, stand_ins)
        tools.result()
    for name, seconds in built.items():
        print(f'Built {name} in {seconds:.1f} s')
    old = receipt()
    base = checked_source(source, old.get('base', {}))
    wanted = {name: part['digest'] for name, part in parts.items()}
    app = folder/'Ready.app'
    whole = bool(old) and old.get('base', {}).get('seal') == base['seal'] and app.is_dir() and old.get('inventory') == inventory(app)
    if old and not whole:
        print('The private app was touched or has another base: making it again')
    elif gone := sorted(old.get('parts', {}).keys()-parts.keys()):
        # What was in the place of that part is only in the development app.
        print('The private app has '+', '.join(gone)+' of before, which is no longer here: making it again')
        whole = False
    differing = [name for name in parts if not whole or old['parts'].get(name) != wanted[name]]
    unsealed = sorted({*(old.get('unsealed', []) if whole else []), *differing})
    quick = quick and whole and set(unsealed) <= {'renderer', 'client', 'translator'}
    if differing or unsealed and not quick:
        require(shutil.disk_usage(root).free > 2 << 30, 'Less than 2 GB free on the lab volume')
        publish(source, app if whole else source, base, parts, differing, wanted, unsealed if quick else [])
        print(f"Signed {', '.join(differing) or 'nothing new'}" + (". The app's seal is still the one of before" if quick else " and the app's seal"))
        print(f'Staged · {time.monotonic()-began:.1f} s')
    else:
        print(f"Nothing to sign{'. The seal of the app is older than '+', '.join(unsealed) if unsealed else ''} · {time.monotonic()-began:.1f} s")
    if prepare:
        prepare_drivers(app)
    print(app)
    return app


def publish(source, origin, base, parts, differing, wanted, unsealed):
    identity = signing_identity(source)
    root, folder = stage_root(), stage_folder()
    check_unused(folder)
    with tempfile.TemporaryDirectory(dir=root, prefix='.modern-') as temporary:
        fresh = Path(temporary)/'Modern'
        fresh.mkdir(mode=0o700)
        app = fresh/'Ready.app'
        sp.run(['/bin/cp', '-cRp', origin, app], check=True)
        # What the third parties of the renderer ask for is the same text, but for the list of Ready's patches.
        notices = [[line for line in file.read_text().splitlines() if not line.startswith('Ready changes in ')]
                   for file in (app/NOTICES, *(ROOT/'RendererLocal/Renderer').glob('ReadyNativeGPU-Licenses.txt'))]
        require(all(n == notices[0] for n in notices), 'Dependencies changed. Use the complete packaging workflow')
        for name in differing:
            place = app/PLACES[name]
            require(not place.is_symlink() and place.parent.is_dir(), f'Unexpected place for {name}')
            # A new file, never a write into one that a process may have open.
            next_file = place.with_name('.next')
            shutil.copy2(parts[name]['product'], next_file)
            next_file.chmod(0o755)
            os.replace(next_file, place)
            if name not in ('owner', 'session'):   # Those two keep their own ad hoc signature and rights.
                sign(identity, place)
        if unsealed:
            for name in differing:
                sp.run(['codesign', '--verify', '--strict', app/PLACES[name]], check=True)
        else:
            sign(identity, app, '--preserve-metadata=entitlements,identifier,flags,runtime')
            check_seal(app, source, [PLACES[name] for name in parts])
        require(launcher_code(app) == base['code'], 'Launcher code changed during signing')
        require(digest(local_file(source, LOCAL_SEAL)) == base['seal'], 'The development app changed during staging')
        document = dict(schema=2, base=base, parts=wanted, unsealed=unsealed, stand_ins=sorted(n for n in parts if parts[n]['stand_in']),
                        installed={PLACES[n]: digest(app/PLACES[n]) for n in parts}, inventory=inventory(app))
        (fresh/'receipt.json').write_text(json.dumps(document, indent=1)+'\n')
        if folder.exists():
            check_unused(folder)    # The copy and its seal took their time.
            swap(fresh, folder)
        else:
            fresh.rename(folder)


def staged_app(stand_ins=False):
    """The private app, if it is still what was published and what the sources of the parts gave."""
    document, app = receipt(), stage_folder()/'Ready.app'
    require(document.get('schema') == 2 and app.is_dir(), 'No private app. Run lab stage-in-process --modern')
    require(stage_folder().resolve(strict=True) == stage_folder(), 'Indirect in-process stage')
    require(document['inventory'] == inventory(app), 'The private app has changed since it was checked. Run lab stage-in-process --modern')
    source = Path(settings()['app']).resolve(strict=True)
    require(document['base']['seal'] == digest(local_file(source, LOCAL_SEAL)), 'The development app has changed. Run lab stage-in-process --modern')
    recorded = json.loads(record_file().read_text()) if record_file().is_file() else {}
    for name, value in document['parts'].items():
        file = Path(recorded.get(name, {}).get('product', '/nonexistent'))
        require(file.is_file() and digest(file) == value, f'The build of {name} is newer than the private app. Run lab stage-in-process --modern')
    for name, (places, skip) in SOURCES.items():
        require(name in document['stand_ins'] or recorded[name]['inputs'] == fingerprint(*places, skip=skip),
                f'The sources of {name} have changed since it was built. Run lab stage-in-process --modern')
    require(stand_ins or not document['stand_ins'], 'The private app has stand-ins: '+', '.join(document['stand_ins']))
    return app


# ---- The translated drivers ---------------------------------------------------------------------

def aot_folder():
    return stage_root()/'Aot'


def read_image(dylib):
    """The struct that a translated library exports (contract C1), found without the tool that wrote it."""
    with dylib.open('rb') as file:
        head = file.read(32)
        size = struct.unpack_from('<I', head, 20)[0]
        head += file.read(size)
        commands = load_commands(head)
        segments, symbols = [], None
        for command, offset, _ in commands:
            if command == 0x19:
                address, _, place, amount = struct.unpack_from('<4Q', head, offset+24)
                segments.append((address, place, amount))
            elif command == 0x2:
                symbols = struct.unpack_from('<4I', head, offset+8)
        require(symbols is not None, f'{dylib.name} has no symbols')
        table, count, strings, length = symbols
        file.seek(strings)
        text = file.read(length)
        file.seek(table)
        found = [value for name, kind, _, _, value in struct.iter_unpack('<IBBHQ', file.read(16*count))
                 if kind & 0x0e == 0x0e and text[name:text.find(b'\0', name)] == b'_ready_aot_image']
        require(len(found) == 1, f'{dylib.name} does not export ready_aot_image')
        place = next((offset+found[0]-address for address, offset, amount in segments if address <= found[0] < address+amount), None)
        require(place is not None, f'{dylib.name} has its description outside the file')
        file.seek(place)
        magic, version, key, flags, elf, base, span, header, start, amount, patched, pointers = struct.unpack('<4I32sqQQqQ2I', file.read(96))
    require((magic, version, key, flags) == (AOT_MAGIC, 1, AOT_KEY, 0),
            f'{dylib.name} is not a translation for thread slot {AOT_KEY}')
    return dict(elf_sha256=elf.hex(), image_span=span, sequences_bytes=amount, patched=patched, thread_pointers=pointers,
                base=found[0]+base, segments=segments)


def changed_words(elf, dylib, image):
    """How many instructions of the driver differ in its translation. Everything else has to be the same byte."""
    original, translated = memoryview(elf.read_bytes()), memoryview(dylib.read_bytes())
    table, size, count = struct.unpack_from('<Q', original, 32)[0], *struct.unpack_from('<2H', original, 54)
    changed = 0
    for i in range(count):
        kind, flags, offset, address, _, length = struct.unpack_from('<2I4Q', original, table+i*size)
        if kind != 1 or not length:
            continue
        where = next((place+image['base']+address-start for start, place, amount in image['segments']
                      if start <= image['base']+address and image['base']+address+length <= start+amount), None)
        require(where is not None, f'{dylib.name} does not hold a whole segment of {elf.name}')
        for at in range(0, length, 65536):
            a, b = original[offset+at:offset+min(at+65536, length)], translated[where+at:where+min(at+65536, length)]
            if a == b:
                continue
            require(flags & 1, f'The translation of {elf.name} changed its data')
            whole = len(a)//4*4
            changed += sum(x != y for x, y in zip(a[:whole].cast('I'), b[:whole].cast('I')))
            require(a[whole:] == b[whole:], f'The translation of {elf.name} changed bytes that are no instruction')
    return changed


def read_manifest(path):
    """{ELF path: (sha256, dylib)} of a manifest whose name is the digest of its content."""
    data = path.read_bytes()
    import hashlib
    require(path.name == f'manifest-{hashlib.sha256(data).hexdigest()}.txt', 'The manifest of the translated drivers is not the one its name says')
    first, *lines = data.decode().splitlines()
    require(first == 'ready-elf-aot 1' and lines, 'Unknown manifest of translated drivers')
    modules = {}
    for line in lines:
        fields = line.split('\t')
        require(len(fields) == 3 and re.fullmatch(r'[0-9a-f]{64}', fields[0]) and fields[1][:1] == fields[2][:1] == '/',
                'Invalid line in the manifest of translated drivers')
        require(fields[1] not in modules, 'The manifest names a driver library twice')
        modules[fields[1]] = (fields[0], Path(fields[2]))
    return modules


def check_translation(app, vendor, manifest, whole=False):
    """The manifest answers for every library of this card's driver as it is on the disk now. `whole` also
    compares every byte of the driver with its translation, without the tool that made it."""
    modules = read_manifest(manifest)
    figures = []

    def one(elf):
        require(str(elf) in modules, f'{elf.name} has no translation in the manifest: the driver would lack it')
        expected, dylib = modules[str(elf)]
        require(digest(elf) == expected, f'{elf.name} is not the file that was translated')
        info = dylib.lstat()
        require(dylib.resolve(strict=True) == dylib and dylib.is_file() and info.st_uid == os.geteuid() and not info.st_mode & 0o022,
                f'The translation of {elf.name} is not a private file')
        image = read_image(dylib)
        require(image['elf_sha256'] == expected and dylib.name.startswith(expected+'-'), f'The translation of {elf.name} is of another file')
        sp.run(['codesign', '--verify', '--strict', dylib], check=True, capture_output=True)
        if whole:
            found, told = changed_words(elf, dylib, image), image['patched']+image['thread_pointers']
            require(found == told, f'{found} instructions of {elf.name} differ in its translation, which says {told}')
        return dict(library=elf.name, elf_bytes=elf.stat().st_size, dylib_bytes=info.st_size,
                    **{k: v for k, v in image.items() if k not in ('elf_sha256', 'base', 'segments')})

    with ThreadPoolExecutor(4) as pool:
        figures += pool.map(one, driver_files(app, vendor))
    return figures


def prepare_drivers(app, vendors=tuple(CARDS)):
    """Translate each card's driver in the lab's own cache and keep the figures of the run."""
    cache = aot_folder()
    cache.mkdir(mode=0o700, parents=True, exist_ok=True)
    tool = local_file(app, TRANSLATOR)
    record = cache/'figures.json'
    known = json.loads(record.read_text()) if record.is_file() else {}
    for vendor in vendors:
        libraries = driver_files(app, vendor)
        before = {p.name for p in cache.glob('*.dylib')}
        began = time.monotonic()
        done = sp.run([tool, 'prepare', '--cache', cache, *libraries], stdout=sp.PIPE, stderr=sp.PIPE, text=True)
        seconds = time.monotonic()-began
        (cache/f'{vendor}.log').write_text(done.stderr)
        require(done.returncode == 0 and done.stdout.strip(), f'ready-elf-aot could not prepare the driver of {CARDS[vendor][0]}:\n{done.stderr[-2000:]}')
        manifest = Path(done.stdout.strip().splitlines()[-1])
        require(manifest.parent.resolve() == cache, 'ready-elf-aot wrote its manifest elsewhere')
        new = {p.name for p in cache.glob('*.dylib')}-before
        entry = dict(manifest=str(manifest), prepare_ms=round(seconds*1e3, 1), libraries=len(libraries), translated=len(new))
        if new or known.get(vendor, {}).get('manifest') != str(manifest):
            entry['modules'] = check_translation(app, vendor, manifest, whole=True)
        else:
            entry['modules'] = known[vendor]['modules']
        if new:
            entry['translation_s'] = round(seconds, 2)
        elif 'translation_s' in known.get(vendor, {}):
            entry['translation_s'] = known[vendor]['translation_s']
        known[vendor] = entry
        patched = sum(m['patched'] for m in entry['modules'])
        print(f"{CARDS[vendor][0]} driver: {len(libraries)} libraries, {len(new)} translated now, {len(libraries)-len(new)} from the cache · "
              f"{patched} instructions replaced · {seconds*1e3:.0f} ms")
    record.write_text(json.dumps(known, indent=1)+'\n')
    # Translations and manifests that no card uses any more.
    kept = {Path(x['manifest']).name for x in known.values()}
    kept |= {dylib.name for name in list(kept) for _, dylib in read_manifest(cache/name).values()}
    for path in [*cache.glob('*.dylib'), *cache.glob('manifest-*.txt')]:
        if path.name not in kept:
            path.unlink()
    return known


def warm_launcher(app, vendor, root):
    """Put the lab's translations in the place where the launcher keeps its own. It would write the same files,
    but at the first start that takes longer than the timer waits for the game."""
    place = root
    for name in ('Caches', 'DriverTranslation', '%04x' % CARDS[vendor][1]):
        place = place/name
        place.mkdir(mode=0o700, exist_ok=True)
        require(place.resolve() == place and not place.stat().st_mode & 0o077, f'{name} in the library is not a private folder')
    entry = json.loads((aot_folder()/'figures.json').read_text())[vendor]
    for _, dylib in read_manifest(Path(entry['manifest'])).values():
        if not (place/dylib.name).exists():
            sp.run(['/bin/cp', '-cp', dylib, place/dylib.name], check=True)
    began = time.monotonic()
    sp.run([app/TRANSLATOR, 'prepare', '--cache', place, *driver_files(app, vendor)], stdout=sp.DEVNULL, stderr=sp.DEVNULL, check=True)
    return time.monotonic()-began


# ---- Before a game starts -----------------------------------------------------------------------

def title_abi(executable):
    """What the title's own file says of the process it will be. The running process confirms it later."""
    image = executable.read_bytes()
    if image[:4] in (b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf'):
        size = 32 if image[3] == 0xbf else 20
        slices = [struct.unpack_from('>2I2Q' if size == 32 else '>4I', image, 8+size*i) for i in range(struct.unpack_from('>I', image, 4)[0])]
        at = next((s[2] for s in slices if s[0] == 0x100000c), None)
        require(at is not None, 'The title has no ARM64 code: this route is for ARM64 titles')
        image = image[at:]
    builds = [struct.unpack_from('<4I', image, offset+8) for command, offset, _ in load_commands(image) if command == 0x32]
    require(len(builds) == 1 and builds[0][0] == 1, 'The title does not say for which macOS it was built')
    _, minimum, sdk, _ = builds[0]
    shown = '.'.join(str(x) for x in (sdk >> 16, sdk >> 8 & 255))
    # macOS keeps x18 for a main executable linked for macOS 11, and for no other one.
    return dict(sdk=shown, minimum='.'.join(str(x) for x in (minimum >> 16, minimum >> 8 & 255)),
                abi='preserved' if (minimum, sdk) == (11 << 16, 11 << 16) else 'standard')


def check_title(executable):
    found = title_abi(executable)
    require(found['abi'] == 'standard',
            f"The title was linked for macOS {found['sdk']} and keeps x18: it uses the original client library, without translation. Run it without --in-process")
    done = sp.run(['codesign', '-d', '--entitlements', '-', '--xml', executable], capture_output=True)
    require(done.returncode == 0, 'The signature of the title cannot be read')
    rights = plistlib.loads(done.stdout) if done.stdout.strip() else {}
    flags = int(re.search(r'flags=0x([0-9a-f]+)', sp.run(['codesign', '-dv', executable], capture_output=True, text=True).stderr)[1], 16)
    lacking = [name for name in ('allow-dyld-environment-variables', 'disable-library-validation')
               if rights.get('com.apple.security.cs.'+name) is not True]
    require(not flags & 0x10000 or not lacking, 'The hardened title does not accept the injected library: it lacks '+' and '.join(lacking))
    return found


def check_launcher(app):
    require(b'READY_NATIVE_IN_PROCESS' in local_file(app, HOST).read_bytes(),
            'The launcher in the private app does not know READY_NATIVE_IN_PROCESS. Build it from these sources and run lab stage-in-process --modern --host LIBRARY')


def check_shim():
    shim = ROOT/SHIM
    require(shim.is_file(), 'The injected library is not built. Run lab build')
    sp.run(['codesign', '--verify', '--strict', shim], check=True, capture_output=True)
    require(b'READY_NATIVE_LOCAL_LIBRARY' in shim.read_bytes(), 'The injected library does not know READY_NATIVE_LOCAL: its source has no in-process route')


def check_drivers(app, vendor):
    figures = aot_folder()/'figures.json'
    require(figures.is_file(), 'The drivers are not translated. Run lab stage-in-process --modern')
    entry = json.loads(figures.read_text()).get(vendor)
    require(entry is not None, f'The driver of {CARDS[vendor][0]} is not translated. Run lab stage-in-process --modern')
    check_translation(app, vendor, Path(entry['manifest']))


def preflight(vendor, title, launcher=True):
    """Everything that must be true before the title starts. Returns the list of what is not."""
    problems, app = [], None

    def check(work):
        try:
            return work()
        except (OSError, ValueError, KeyError, StopIteration, struct.error, RuntimeError, sp.CalledProcessError) as error:
            problems.append(str(error))

    app = check(staged_app)
    check(check_shim)
    if app:
        if launcher:
            check(lambda: check_launcher(app))
        check(lambda: check_drivers(app, vendor))
    check(lambda: check_title(title))
    return problems


# ---- A title through the door, without Ready's window --------------------------------------------

def title_program(name):
    require(name in TITLES, 'Use --client '+', '.join(TITLES))
    return ROOT/f'Build/Titles/ReadyTitle{TITLES[name]}.app/Contents/MacOS/ReadyTitle{TITLES[name]}'


def private_environment():
    return dict(HOME=os.environ['HOME'], TMPDIR=os.environ['TMPDIR'], PATH='/usr/bin:/bin')


def title_environment(app, run, vendor, door, manifest, extra=(), pyrowave=False):
    """Contract C5: what Ready gives the title's process on this route, and nothing of the separate one."""
    driver = str(driver_files(app, vendor)[0])
    values = dict(private_environment(), READY_NATIVE_LOCAL='1', READY_NATIVE_LOCAL_LIBRARY=str(app/RENDERER), READY_SHARED_DOOR=str(door),
                  READY_SHARED_OWNER=str(app/OWNER), READY_SHARED_GPU=card_id(vendor), READY_SHARED_ROLE='game', READY_SHARED_QUIET='1',
                  READY_ELF_AOT_MANIFEST=str(manifest), READY_NATIVE_GPU_CACHE=str(run/'cache'), READY_NATIVE_PROFILE_DIR=str(run/'raw'),
                  READY_HOSTED_FRAMES_IN_FLIGHT='3', **dict(extra))
    if vendor == 'amd':
        values.update(READY_AMD_ICD=driver, MESA_SHADER_CACHE_DISABLE='true')
    else:
        values.update(READY_NVIDIA_ICD=driver, READY_ELF_CACHE_HOME=str(run/'elf'), READY_ELF_HOST_DIRS=str(run/'elf'))
    if pyrowave:
        values['READY_NATIVE_GPU_PYROWAVE'] = '1'
    require('READY_NATIVE_GPU_FD' not in values, 'The separate route and this one exclude each other')
    return values


class Lines(threading.Thread):
    """Copies a stream to a file and answers for the lines that have come."""
    def __init__(self, stream, path):
        super().__init__(daemon=True)
        self.stream, self.path, self.lines, self.changed, self.over = stream, path, [], threading.Condition(), False
        self.start()

    def run(self):
        with self.path.open('w') as out:
            for line in self.stream:
                out.write(line)
                out.flush()
                with self.changed:
                    self.lines.append(line.rstrip('\n'))
                    self.changed.notify_all()
        self.stream.close()
        with self.changed:
            self.over = True
            self.changed.notify_all()

    def wait(self, start, seconds):
        """The rest of the first line that begins with start, or None."""
        def found():
            return next((line[len(start):] for line in self.lines if line.startswith(start)), None)
        with self.changed:
            self.changed.wait_for(lambda: self.over or found() is not None, seconds)
            return found()


def start_watch(program, folder):
    """The list of processes and their processor time, from before the title until after it."""
    watcher = sp.Popen([ROOT/'Build/processes', program, folder, '200'], stdout=sp.PIPE)
    if line_of(watcher.stdout, b'watching', 10) is None:
        stop_watch(watcher)
        raise RuntimeError('The process watch did not start')
    return watcher


def stop_watch(watcher):
    if watcher.poll() is None:
        watcher.terminate()
    watcher.wait(timeout=10)
    watcher.stdout.close()


def ended(process, seconds, name):
    """Its status. A program that outlives its time is asked to end, then ended."""
    try:
        return process.wait(timeout=seconds)
    except sp.TimeoutExpired:
        process.terminate()
        try:
            process.wait(timeout=15)
        except sp.TimeoutExpired:
            process.kill()
            process.wait(timeout=10)
        raise RuntimeError(f'{name} did not end in {seconds} s') from None


SERVICE_END = 60  # Seconds for the service to stop the card and leave, once its input is closed.


def run_title(app, run, vendor, registry, client, arguments, manifest, *, pyrowave=False, extra=(), limit=120, program=None):
    """Service, door, title, in this order, then the same way back. Returns the title's status."""
    program = program or title_program(client)
    contents = app/'Contents'
    base = dict(private_environment(), READY_SHARED_QUIET='1', READY_LINUX_GPU_VENDOR=vendor, READY_LINUX_GPU_PCI_ID=str(registry))
    code = cdhash(program)
    # sockaddr_un is short: keep the service's address in a private folder with a short name.
    place = Path(tempfile.mkdtemp(prefix='ready-lab.', dir='/private/tmp'))
    problems, status, watcher = [], None, None
    try:
        with (run/'owner.log').open('wb') as notes, (run/'door-errors.log').open('wb') as complaints, \
                (run/'title.log').open('wb') as output:
            (run/'processes').mkdir(mode=0o700)
            watcher = start_watch(program, run/'processes')
            service = sp.Popen([contents/'MacOS/ReadyEngine', '--gpu-service', place/'gpu.sock'], stdin=sp.PIPE, stdout=sp.PIPE,
                               stderr=notes, env=dict(base, READY_TELEMETRY_FILE=str(run/'sensors/owner.bin')), cwd=run, text=True, errors='replace')
            told = Lines(service.stdout, run/'service.log')
            envoy = keeper = None
            try:
                require(told.wait('RK_SERVICE ready', 90) is not None, 'The GPU service did not start')
                envoy = sp.Popen([contents/'Helpers/ReadyGPUOwner', '--join', place/'gpu.sock', 'title', program, code], stdin=sp.DEVNULL,
                                 stdout=sp.PIPE, stderr=complaints, env=base, cwd=run, text=True, errors='replace')
                door = Lines(envoy.stdout, run/'door.log')
                address = door.wait('RK_TITLE door=', 20)
                require(address and address.startswith('/'), 'The service opened no door for the title')
                keeper = sp.Popen([ROOT/'Build/title-keeper', '--shim', ROOT/SHIM, '--log', run/'hosted.jsonl', '--limit', str(limit),
                                   *(['--pyrowave'] if pyrowave else []), '--', program, *arguments], stdin=sp.DEVNULL, stdout=output, stderr=sp.STDOUT,
                                  env=title_environment(app, run, vendor, address, manifest, extra, pyrowave), cwd=run)
                try:
                    status = ended(keeper, limit+30, 'The title')
                except RuntimeError as error:
                    problems.append(str(error))
                try:
                    if left := ended(envoy, 30, 'The envoy of the title'):
                        problems.append(f'The envoy of the title ended with {left}')
                except RuntimeError as error:
                    problems.append(str(error))
            finally:
                for process in (keeper, envoy):
                    if process and process.poll() is None:
                        process.terminate()
                        process.wait(timeout=20)
                if envoy:
                    door.join(timeout=10)
                service.stdin.close()
                try:
                    if left := service.wait(timeout=SERVICE_END):
                        problems.append(f'The GPU service ended with {left}')
                except sp.TimeoutExpired:
                    # It owns the card. A signal here would leave the card as it is, in the middle of its work.
                    problems.append(f'The GPU service, process {service.pid}, is still closing after {SERVICE_END} s and was left alone. The card is not free')
                told.join(timeout=10)
    finally:
        if watcher:
            stop_watch(watcher)
        shutil.rmtree(place)
    require(not problems, '. '.join(problems))
    return status


# ---- Evidence -----------------------------------------------------------------------------------
# Each source is written by another program, or by another part of the same one, and each must name the
# same process. A source that is not there is a refusal, like one that disagrees.

OPEN = re.compile(r'READY_NATIVE_ROUTE v=1 phase=open pid=(\d+) vendor=([0-9a-f]{4}) device=([0-9a-f]{4}) mode=([012]) abi=([12])(?: .*)?')
CLOSED = re.compile(r'READY_NATIVE_ROUTE v=1 phase=closed pid=(\d+) submitted=(\d+) deferred=(\d+) receipts=(\d+) async=(\d+) serial=(\d+) errors=(\d+)(?: .*)?')
TROUBLE = re.compile(r'^READY_NATIVE_LOCAL (?:refused:|first failed submission=|the card did not stop).*$', re.M)
IN_GUEST = ('lab', 'metal', 'transport', 'drawable', 'renderer')


def keeper_evidence(text):
    """The process that the hidden host started, by its own word and by the host's protocol."""
    began = re.findall(r'^keeper title=(\d+) host=(\d+)$', text, re.M)
    done = re.findall(r'^keeper title=(\d+) bound=(-?\d+) status=(\d+) late=(\d) first=(\d) presents=(\d+) pictures=(\d+) readable=(\d+) distinct=(\d+) backwards=(\d+) visible=(\d)$', text, re.M)
    require(len(began) == len(done) == 1 and began[0][0] == done[0][0], 'The hidden host did not account for one title')
    pid, bound, status, late, first, presents, pictures, readable, distinct, backwards, visible = map(int, done[0])
    require(bound == pid, 'The injected library that reached the host is not in the title that was started')
    require(not late and not visible, 'The title ran out of time or showed a window')
    return dict(pid=pid, host=int(began[0][1]), status=status, presents=presents, pictures=pictures, readable=readable,
                distinct=distinct, backwards=backwards)


def door_evidence(text, guest):
    """The service's own account: which process its door let in, and that it saw it end."""
    # The proxy says it (Join.h). In a launch through Ready the launcher repeats it in its log.
    lines = re.findall(r'^(?:RK_TITLE|READY_NATIVE_TITLE) (door|admitted|ended|refused|failed)=(.*)$', text, re.M)
    refused, failed = ([value for what, value in lines if what == wanted] for wanted in ('refused', 'failed'))
    require(not refused, 'The service refused the title: reason '+', '.join(refused))
    require(not failed, 'The launcher gave the title up: '+', '.join(failed))
    values = {what: [v for w, v in lines if w == what] for what in ('admitted', 'ended')}
    require(len(values['admitted']) == 1, 'The service has no single admission of a title')
    require(values['admitted'] == [str(guest)], f"The service admitted process {values['admitted'][0]}, not the title {guest}")
    require(values['ended'] == [str(guest)], 'The service did not see the admitted title end')
    require([what for what, _ in lines] == ['door', 'admitted', 'ended'], 'The service did not open a door, let the title in and see it end, in this order')
    return guest


def process_evidence(folder, guest):
    """No renderer process, and the owner of the card in a process of its own, by the kernel's list."""
    path = folder/'processes.csv'
    require(path.is_file(), 'The list of processes is missing')
    with path.open(newline='') as file:
        rows = list(csv.DictReader(file))
    require(rows and rows[-1]['role'] == 'complete' and int(rows[-1]['samples']) >= 3, 'The watch of the processes is not complete')
    looks = int(rows[-1]['samples'])
    by = {}
    for row in rows[:-1]:
        by.setdefault(row['role'], []).append(row)
    require('renderer' not in by, 'A separate renderer process ran: '+', '.join(r['pid'] for r in by.get('renderer', [])))
    titles = {int(r['pid']) for r in by.get('title', [])}
    require(titles == {guest}, f'The processes of the title that were seen are {sorted(titles)}, not {guest}')
    title = by['title'][0]
    owners = [r for r in by.get('service', []) if r['path'].endswith('/ReadyGPUOwner')]
    require(len({r['pid'] for r in owners}) == 1, 'The owner of the card was not seen in one process of its own')
    owner = owners[0]
    require(int(owner['pid']) != guest and int(owner['first_ns']) <= int(title['first_ns']) and int(owner['last_ns']) >= int(title['last_ns']),
            'The owner of the card did not cover the life of the title')
    return dict(owner=int(owner['pid']), looks=looks, seen=int(title['samples']))


def last_row(path):
    """The last whole row of a trace file, or None."""
    import native_profile
    size = native_profile.ROW.size
    with path.open('rb') as file:
        whole = file.seek(0, os.SEEK_END)//size
        if not whole:
            return None
        file.seek((whole-1)*size)
        return native_profile.ROW.unpack(file.read(size))


def trace_evidence(raw, guest, host):
    """Numeric traces: every one of the title's streams from the title's process, whole, and none of a separate route."""
    import native_profile
    found = {}
    for path in sorted(raw.glob('*.rnp*')):
        match = re.fullmatch(r'([a-z]+)-(\d+)(?:\.([1-9]\d*))?\.rnp(-incomplete)?', path.name)
        require(match is not None and not path.is_symlink() and path.is_file(), f'Unexpected trace {path.name}')
        component, pid = match[1], int(match[2])
        if component == 'host':
            require(host is None or pid == host, 'The pictures were received by another program than the session')
        elif component in IN_GUEST:
            require(pid == guest, f'{"Separate renderer evidence" if component == "renderer" else "Trace of another process"}: {path.name}, the title is {guest}')
        else:
            raise RuntimeError(f'Unexpected trace {path.name}')
        if not match[4]:     # That file only marks a trace that was not closed. It has no rows.
            found.setdefault(component, {})[int(match[3] or 0)] = path
    for component, segments in found.items():
        require(sorted(segments) == list(range(len(segments))), f'A segment of the {component} trace is missing')
        found[component] = [segments[i] for i in range(len(segments))]
        last = last_row(found[component][-1])
        require(last is None or last[0] != native_profile.TRUNCATED, f'The {component} trace says that it lost rows')
    stamps = {kind: [row[3:7] for path in found.get('lab', []) for row in native_profile.read(path) if row[0] == kind] for kind in (50, 92)}
    require(stamps[92] == [(guest, 8, 0, 0)] and len(stamps[50]) == 1, 'The injected library of this lab did not sign the trace of the title')
    version, preserved, _, pages = stamps[50][0]
    require(version == 3 and preserved == 1 and pages == 16384, 'The process of the title does not have the standard ARM64 ABI')
    for component, name in (('metal', 'frontend'), ('renderer', 'renderer')):
        require(any(path.stat().st_size for path in found.get(component, [])), f'The {name} left no trace in the title')
    completed, answered, failed, pictures_failed, setups = [], 0, [], 0, []
    for path in found.get('transport', []):
        for row in native_profile.read(path):
            if row[0] == 22:
                setups.append(row[3])
            elif row[0] == 28:       # The kinds of events in ReadyNativeTransport.c.
                if row[3] == 1:
                    completed.append(row[4])
                    answered = row[2]
                elif row[3] == 2:
                    failed.append(row[4])
                elif row[3] == 4:
                    pictures_failed += 1
    # The setup row says what the frontend talks to: 0 a socket, 1 a shared ring, 2 the renderer in its process.
    require(setups == [2], 'The frontend did not set up one renderer in its own process'
            + (': the trace has the setup of the separate route' if set(setups) & {0, 1} else ''))
    # Also of a title that then ended without its closing account: that is how a lost card looks.
    require(not failed, f'{len(failed)} submissions of the title failed, the first is number {failed[0] if failed else 0}')
    submitted, written = {}, 0
    for path in found['metal']:
        for row in native_profile.read(path):
            written = max(written, row[2])
            if row[0] == 15 and row[5] and row[6]:
                submitted[row[5]] = row[1]
    pictures = {row[3] for path in found.get('host', []) for row in native_profile.read(path) if row[0] == 1}
    return dict(components=sorted(found), completed=completed, answered=answered, submitted=submitted, written=written,
                pictures=len(pictures), pictures_failed=pictures_failed)


def renderer_evidence(log, numbers, guest, mode=None):
    """The renderer's own lines: where it opened, on which card, and its account at the end if it made one."""
    if trouble := TROUBLE.search(log):
        raise RuntimeError('The renderer reported a failure: '+trouble[0][:300])
    lines = [line for line in log.splitlines() if line.startswith('READY_NATIVE_ROUTE ')]
    opened = [m for line in lines if (m := OPEN.fullmatch(line))]
    require(len(opened) == 1, 'The renderer did not say once where it opened')
    pid, vendor, device, output, abi = opened[0].groups()
    require(int(pid) == guest, f'The renderer opened in process {pid}, not in the title {guest}')
    if numbers is None:
        require(vendor == '106b', 'The test build of the renderer opened a card')
    else:
        require((int(vendor, 16), int(device, 16)) == tuple(numbers), f'The renderer opened {vendor}:{device}, not the card that was asked for')
    require(abi == '1', 'The renderer opened with the preserved-x18 ABI, which is not this route')
    require(mode is None or int(output) == mode, 'The renderer opened with another output')
    adapters = re.findall(r'^READY_NATIVE_METAL adapter=([0-9a-f]{4}):([0-9a-f]{4})(?: |$)', log, re.M)
    # The test build takes the only device there is and does not name it.
    require(adapters == [(vendor, device)] or numbers is None and not adapters, 'Vulkan opened another adapter than the admitted card')
    closed = [m for line in lines if (m := CLOSED.fullmatch(line))]
    require(len(closed) <= 1 and len(lines) == 1+len(closed), 'Unknown or repeated lines of the route')
    if not closed:
        return dict(mode=int(output), closed=None)
    require(lines.index(closed[0].string) > lines.index(opened[0].string), 'The renderer closed before it opened')
    closer, *numbers_ = map(int, closed[0].groups())
    submitted, deferred, receipts, asynchronous, serial, errors = numbers_
    require(closer == guest, 'Another process closed the renderer')
    require(submitted > 0 and deferred == receipts and asynchronous == serial and receipts+asynchronous >= submitted and not errors,
            'The renderer did not complete what the title submitted: '+closed[0].string.split('phase=closed ')[1])
    return dict(mode=int(output), closed=dict(submitted=submitted, receipts=receipts, asynchronous=asynchronous))


LOST_ROWS = 256   # The frontend writes its files every 50 ms. A process that is killed or aborts takes the rest with it.


def receipts_evidence(renderer, traces, cut=False):
    """Completed submissions, by the renderer's closing account or, for a title that ends without letting it
    make one, by the completions that reached the title in order. `cut`: the title did not end by itself."""
    completed, submitted, account, second = traces['completed'], traces['submitted'], renderer['closed'], 1_000_000_000
    done, asked = len(completed), len(submitted)
    require(completed == list(range(1, done+1)), 'Completions are missing in the trace, came twice or are out of order')
    if account:
        # The account says that all is done. In good order, every row about it is in the files.
        lost = LOST_ROWS if cut else 0
        require(0 <= account['asynchronous']-done <= lost, 'The renderer and the title count different completions')
        require(0 <= account['submitted']-asked <= lost, f"The renderer counts {account['submitted']} submissions and the trace of the title {asked}")
        return dict(source='closing account', completed=account['asynchronous']+account['receipts'], submitted=account['submitted'])
    require(done, 'No receipt of a completed submission: no closing account and no completions in the trace')
    # What was on its way at the end was submitted at the end. Older work without an answer is a card that hung, or half a trace.
    waiting = [start for serial, start in submitted.items() if serial > done]
    unwritten = [serial for serial in completed if serial not in submitted]
    require(len(waiting) <= LOST_ROWS and (not unwritten or unwritten[0] > done-LOST_ROWS),
            f'{asked} submissions and {done} completions in the trace do not belong together')
    require(not waiting or max(waiting)-min(waiting) <= second, f'{len(waiting)} submissions of more than a second have no answer in the trace')
    require(not unwritten or traces['answered']-traces['written'] <= second, 'The trace of the submissions ends before that of their completions')
    return dict(source='trace, the title ended without a closing account', completed=done, submitted=done+len(waiting))


def check_ending(receipts, abrupt):
    """A test title ends in good order, so its renderer has to close, unless the title was told to leave without."""
    require(abrupt or receipts['source'] == 'closing account', 'The renderer made no closing account, and the title ended as it should')


def route_evidence(run, guest, numbers, *, log, admission, processes, host=None, mode=None, images=False, cut=False, save=True):
    """Compare every source for one finished run. Returns the evidence, and writes it in route-evidence.json."""
    owner = process_evidence(processes, guest)
    traces = trace_evidence(run/'raw', guest, host)
    door_evidence(admission, guest)
    renderer = renderer_evidence(log, numbers, guest, mode)
    require(owner['owner'] != host, 'The owner of the card is not in a process of its own')
    receipts = receipts_evidence(renderer, traces, cut)
    if images:
        require(traces['pictures'] > 0, 'No picture of the title was received')
    result = dict(schema=1, route='in-process', pid=dict(session=guest, admission=guest, renderer=guest, traces=guest, processes=guest),
                  card='%04x:%04x' % tuple(numbers), owner=owner, traces=traces['components'], pictures=traces['pictures'], pictures_failed=traces['pictures_failed'], receipts=receipts,
                  output=('framebuffer', 'display', 'pyrowave')[renderer['mode']])
    if save:
        (run/'route-evidence.json').write_text(json.dumps(result, indent=1)+'\n')
    return result


def session_evidence(run, guest, numbers):
    """The launcher's own result of the session. The title's status is only reported: some end badly after all is drawn."""
    path = run/'session-result.json'
    require(path.is_file() and not path.is_symlink() and path.stat().st_size <= 65536, "The launcher's result of the session is missing")
    session = json.loads(path.read_bytes())
    require(session.get('schema') == 1 and all(session.get(key) is True for key in ('hosted', 'gameStarted', 'contextReleased', 'supervisorExited')),
            'The launcher did not run and close one hosted session')
    route = session.get('nativeGPU') or {}
    require(not route.get('appleFallback'), "The launcher fell back to the Mac's GPU")
    require(route.get('metalExecution') == 'in-process', "The launcher did not start the title for this route: it says "+repr(route.get('metalExecution')))
    require((route.get('vendor'), route.get('device')) == tuple(numbers), 'The launcher ran the title on another card')
    require(route.get('titlePID') == guest, f"The launcher let the owner admit process {route.get('titlePID')}, not the timed title {guest}")
    # An owner that serves the library too stays. One made for this title has to have ended.
    require(route.get('ownerExit', 0 if route.get('dedicated') is False else None) == 0, f"The owner of the card ended with {route.get('ownerExit')}")
    return session.get('exitStatus')


def benchmark_evidence(run, guest, ready, numbers, save=True):
    """The same comparison for a game that Ready started. The timer gave its number, and Ready's."""
    status = session_evidence(run, guest, numbers)
    launcher, title = [(run/name).read_text(errors='replace') for name in ('stderr.log', 'game.log')]
    # The title's output is in the session's log. An output of Ready with the same lines would be another renderer.
    require('READY_NATIVE_ROUTE ' in title and 'READY_NATIVE_ROUTE ' not in launcher, 'The route of the renderer is not in the one log of the title')
    result = route_evidence(run, guest, numbers, log=launcher+'\n'+title, admission=launcher, processes=run/'processes', host=ready, mode=2, images=True, cut=bool(status), save=False)
    if status:
        print(f'WARNING: the title ended with status {status} after the benchmark')
        result['title_status'] = status
    if save:
        (run/'route-evidence.json').write_text(json.dumps(result, indent=1)+'\n')
    return result


# ---- The same route on the Mac's own GPU ---------------------------------------------------------
# The renderer's test build has another name and another driver, and no owner: it cannot stand for the
# card, and its evidence says so. All the rest is what a title gets on a card.

DEVELOPMENT = 'ReadyNativeLocalDevelopment.dylib'


def development_renderer():
    if '--development' not in (ROOT/'Engine/NativeGames/build.py').read_text():
        raise Missing("missing component\n  renderer: Engine/NativeGames/build.py has no test build for this Mac's GPU")
    # In the folder of the real one: cargo knows its sources by their path.
    folder = ROOT/'RendererLocal/Renderer'
    folder.mkdir(mode=0o700, parents=True, exist_ok=True)
    places, skip = SOURCES['renderer']
    inputs, mark, product = fingerprint(*places, skip=skip), folder/'development-inputs', folder/DEVELOPMENT
    if not product.is_file() or not mark.is_file() or mark.read_text() != inputs:
        sdk = Path(settings()['sdk'])
        (folder.parent/'development.log').unlink(missing_ok=True)
        run_build('development', [sys.executable, '-B', ROOT/'Engine/NativeGames/build.py', '--output', folder, '--vulkan', sdk,
                                  '--pyrowave', sdk.parent/'pyrowave', '--development'],
                  env=rust_environment(folder))
        sign('-', product)
        mark.write_text(inputs)
    return product


def development_evidence(run, keeper, log, abrupt):
    """What can be compared without a card: everything but the service, the owner and the driver."""
    guest = keeper['pid']
    with (run/'processes/processes.csv').open(newline='') as file:
        rows = list(csv.DictReader(file))
    require(rows[-1]['role'] == 'complete', 'The watch of the processes is not complete')
    require({int(r['pid']) for r in rows if r['role'] == 'title'} == {guest} and not any(r['role'] == 'renderer' and int(r['parent']) in (guest, keeper['host']) for r in rows),
            'The processes that were seen are not the one title')
    traces = trace_evidence(run/'raw', guest, keeper['host'])
    renderer = renderer_evidence(log, None, guest, 0)
    result = dict(schema=1, route='in-process', card="development build, this Mac's GPU", pid=guest, traces=traces['components'],
                  receipts=receipts_evidence(renderer, traces, abrupt))
    check_ending(result['receipts'], abrupt)
    (run/'route-evidence.json').write_text(json.dumps(result, indent=1)+'\n')
    return result


def show_development(e):
    print(f"Drawn in the title's own process {e['pid']} on this Mac's GPU by the renderer's test build: no card, no service, no translated driver\n"
          f"  {e['receipts']['completed']} completed submissions ({e['receipts']['source']}) · traces {' '.join(e['traces'])}")


def show_evidence(e):
    print(f"Drawn in the title's own process {e['pid']['session']} on {e['card']}: the session, the service's admission, the renderer, "
          f"{len(e['traces'])} traces and the list of processes agree\n"
          f"  owner of the card {e['owner']['owner']} · no renderer process in {e['owner']['looks']} looks · "
          f"{e['receipts']['completed']} completed submissions ({e['receipts']['source']}) · {e['pictures']} pictures received"
          + (f" · {e['pictures_failed']} could not be made" if e['pictures_failed'] else ''))

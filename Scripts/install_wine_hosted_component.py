#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Publish immutable Wine hosting components only from matching frontend evidence.

Only bridge/driver files and a small loader projection are staged. Source
engines, prefixes, games and account storage are never rewritten. A failed
candidate is retained without replacing the active selector.
"""
import argparse
from contextlib import contextmanager
import fcntl
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from ready_runtime_document import load_runtime_document
from runtime_install_layout import inventory as runtime_inventory

ROOT = Path(__file__).resolve().parents[1]
FIELDS = ('runtimeLauncher', 'launcher', 'wineExecutable', 'wineserver',
          'driver', 'driverPE', 'bridge', 'runtimeOverlay')
CORE = ('bin/wine', 'lib/wine/x86_64-unix/wine', 'lib/wine/x86_64-unix/ntdll.so')
DRIVERS = ('x86_64-unix/winemac.so', 'x86_64-windows/winemac.drv')
HOSTED_ENGINES = ('vulkanKosmic', 'vulkanMolten', 'dxmtMetal', 'd3dMetal')
MAX_DOCUMENT = 8 * 1024 * 1024

class InstallFailure(ValueError):
    pass

def fail(message):
    raise InstallFailure(message)

def digest_valid(value):
    return isinstance(value, str) and len(value) == 64 and all(c in '0123456789abcdef' for c in value)

def canonical(raw, *, directory=False):
    path = Path(raw).resolve(strict=True)
    if directory:
        info = path.lstat()
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o022:
            fail('Directory must be owned and not writable by other users')
    return path

def exact_path(raw):
    if not isinstance(raw, str) or not raw.startswith('/') or '\0' in raw:
        fail('A canonical absolute component path is required')
    path = Path(raw)
    if str(path) != raw or path.resolve(strict=True) != path:
        fail('Aliased component path refused')
    return path

def identity(info):
    return (info.st_dev, info.st_ino, info.st_size, info.st_mode, info.st_uid,
            info.st_mtime_ns, info.st_ctime_ns)

@dataclass(frozen=True)
class FileSnapshot:
    path: Path
    sha256: str
    attributes: tuple

    @classmethod
    def capture(cls, raw, *, executable=False, exact=False):
        path = exact_path(raw) if exact else canonical(raw)
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC)
        try:
            before = os.fstat(fd)
            if not stat.S_ISREG(before.st_mode) or before.st_uid != os.getuid() or before.st_mode & 0o022:
                fail('Component input is not an owned, protected regular file')
            if executable and not before.st_mode & 0o111:
                fail('Component executable is not executable')
            with os.fdopen(fd, 'rb', closefd=False) as stream:
                checksum = hashlib.sha256()
                for block in iter(lambda: stream.read(1024 * 1024), b''):
                    checksum.update(block)
                digest = checksum.hexdigest()
            after, named = os.fstat(fd), path.lstat()
            if identity(before) != identity(after) or identity(after) != identity(named):
                fail('Component input changed while it was being read')
            return cls(path, digest, identity(after))
        finally:
            os.close(fd)

    def record(self):
        return {'path': str(self.path), 'sha256': self.sha256}

    def revalidate(self):
        current = self.capture(self.path)
        if current.path != self.path or current.sha256 != self.sha256 or current.attributes != self.attributes:
            fail('Input changed during component staging; active selector preserved')

    def document(self):
        if self.attributes[2] > MAX_DOCUMENT:
            fail('Component document is too large')
        value = json.loads(self.path.read_text())
        self.revalidate()
        if not isinstance(value, dict):
            fail('Component document must be an object')
        return value

def record_snapshot(record, *, executable=False):
    if not isinstance(record, dict) or not digest_valid(record.get('sha256')):
        fail('Invalid component file binding')
    value = FileSnapshot.capture(record.get('path'), executable=executable, exact=True)
    if value.sha256 != record['sha256']:
        fail('Component binding changed; preserved for inspection')
    return value

def protected_directory(path):
    path = exact_path(str(path))
    info = path.lstat()
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o022:
        fail('Unprotected component directory')
    return path

def relative_path(value):
    if not isinstance(value, str) or not value or value.startswith('/') or '\\' in value or '\0' in value:
        fail('Invalid projected inventory path')
    if any(part in ('', '.', '..') for part in value.split('/')):
        fail('Invalid projected inventory path')
    return value

def validate_stage(stage):
    protected_directory(stage)
    expected = {'x86_64-unix', 'x86_64-windows', *DRIVERS}
    found = set()
    for directory, names, files in os.walk(stage, followlinks=False, onerror=lambda error: (_ for _ in ()).throw(error)):
        for name in names + files:
            path = Path(directory) / name
            relative = str(path.relative_to(stage))
            info = path.lstat()
            wanted_directory = relative in ('x86_64-unix', 'x86_64-windows')
            if relative not in expected or info.st_uid != os.getuid() or info.st_mode & 0o022:
                fail('Unapproved driver namespace entry')
            if wanted_directory and not stat.S_ISDIR(info.st_mode):
                fail('Aliased driver namespace')
            if not wanted_directory and not stat.S_ISREG(info.st_mode):
                fail('Aliased driver file')
            found.add(relative)
    if found != expected:
        fail('Incomplete driver stage inventory')

def validate_projection(selector, *, runtime=None, configuration=None, component=None):
    if isinstance(selector,dict) and selector.get('capabilities',[])not in ([],['window-session-v1']):
        fail('Unknown Wine window component capability')
    """Verify files, every projected entry, link destination and namespace."""
    if not isinstance(selector, dict) or selector.get('schema') != 1 or selector.get('architectures') != ['x86_64']:
        fail('Invalid hosted component selector')
    bindings = {key: record_snapshot(selector.get(key), executable=key in FIELDS[:4]) for key in FIELDS}
    manifest = bindings['runtimeOverlay'].document()
    if manifest.get('schema') != 1 or manifest.get('kind') != 'ready-wine-runtime-overlay' or manifest.get('architecture') != 'x86_64' or manifest.get('noServerWaitOrKill') is not True:
        fail('Invalid runtime projection contract')
    root = protected_directory(exact_path(manifest.get('root')))
    source = protected_directory(exact_path(manifest.get('runtimeRoot')))
    stage = protected_directory(exact_path(manifest.get('driverStage')))
    if root == source or root.is_relative_to(source):
        fail('Projection would modify its source runtime')
    if runtime is not None and source != runtime:
        fail('Projection belongs to a different selected provider')
    if component is not None:
        if root != component / 'projection/runtime-overlay' or stage != component / 'driver-stage' or bindings['bridge'].path != component / 'libReadyWineHostedBridge.dylib':
            fail('Cached component paths leave their immutable version')
        if bindings['launcher'].path != component / 'projection/ready-wine-hosted' or bindings['runtimeOverlay'].path != component / 'projection/runtime-overlay.json':
            fail('Cached projection paths leave their immutable version')
    if bindings['runtimeLauncher'].path != source / 'bin/ready-wine' or bindings['wineExecutable'].path != root / 'lib/wine/x86_64-unix/wine':
        fail('Projection loader identity does not match its provider')
    for key in ('runtimeLauncher', 'launcher', 'wineExecutable'):
        if manifest.get(key) != selector[key]:
            fail('Projection file bindings changed')
    if configuration is not None and manifest.get('runtimeDocument') != configuration.record():
        fail('Projection was not built from the verified runtime configuration')
    validate_stage(stage)
    projected_drivers = {'lib/wine/' + key: bindings[field].path
                         for key, field in zip(DRIVERS, ('driver', 'driverPE'))}
    if any(value != stage / relative for relative, value in zip(DRIVERS, projected_drivers.values())):
        fail('Projected driver namespace changed')
    entries = manifest.get('entries')
    if not isinstance(entries, list) or not entries or len(entries) > 16384:
        fail('Invalid projected inventory')
    expected, directories, copies, drivers = set(), set(), set(), set()
    for entry in entries:
        if not isinstance(entry, dict):
            fail('Invalid projected entry')
        relative = relative_path(entry.get('path'))
        if relative in expected:
            fail('Duplicate projected inventory path')
        expected.add(relative)
        path = root / relative
        parent = path.parent
        while parent != root:
            directories.add(str(parent.relative_to(root)))
            parent = parent.parent
        info = path.lstat()
        if info.st_uid != os.getuid():
            fail('Unowned projected entry')
        if entry.get('type') == 'copy':
            if relative not in CORE:
                fail('Unapproved runtime copy')
            original = exact_path(entry.get('source'))
            if not original.is_relative_to(source) or original != (source / relative).resolve(strict=True):
                fail('Runtime copy belongs to another provider')
            record_snapshot({'path': str(path), 'sha256': entry.get('sha256')})
            record_snapshot({'path': str(original), 'sha256': entry.get('sha256')})
            copies.add(relative)
        elif entry.get('type') == 'symlink':
            target = entry.get('target')
            if not isinstance(target, str) or not target.startswith('/') or not stat.S_ISLNK(info.st_mode) or os.readlink(path) != target:
                fail('Projected link changed')
            resolved = canonical(target)
            if relative in projected_drivers:
                if resolved != projected_drivers[relative]:
                    fail('Projected driver link changed')
                drivers.add(relative)
            elif not resolved.is_relative_to(source):
                fail('Projected link leaves its selected provider')
            if entry.get('targetKind') == 'file':
                record_snapshot({'path': str(resolved), 'sha256': entry.get('sha256')})
            elif entry.get('targetKind') == 'directory':
                protected_directory(resolved)
            else:
                fail('Invalid projected link type')
        else:
            fail('Unapproved projected file type')
    if copies != set(CORE) or drivers != set(projected_drivers):
        fail('Incomplete runtime loader/driver projection')
    found = set()
    for directory, names, files in os.walk(root, followlinks=False, onerror=lambda error: (_ for _ in ()).throw(error)):
        for name in names + files:
            path = Path(directory) / name
            relative = str(path.relative_to(root))
            if relative not in expected | directories or path.lstat().st_uid != os.getuid():
                fail('Unlisted projected entry')
            if relative in directories:
                protected_directory(path)
            found.add(relative)
    if found != expected | directories:
        fail('Projection inventory incomplete')
    for snapshot in bindings.values():
        snapshot.revalidate()
    return manifest

def private(path, value):
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    protected_directory(path.parent)
    fd, name = tempfile.mkstemp(prefix='.ready-component-', dir=path.parent)
    try:
        with os.fdopen(fd, 'w') as stream:
            os.fchmod(stream.fileno(), 0o600)
            json.dump(value, stream, indent=2)
            stream.write('\n')
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(name, path)
    finally:
        if os.path.exists(name):
            os.unlink(name)

def engine_path(config, key, engine, fallback):
    values = config.get(key) or {}
    if not isinstance(values, dict):
        fail('Invalid graphics engine path map')
    value = values.get(engine, config.get(fallback))
    if not isinstance(value, str):
        fail('Selected runtime executable is unavailable')
    return canonical(value)

def project_runtime(recipe, runtime, component, configuration):
    subprocess.run([sys.executable, str(recipe), '--runtime', str(runtime),
                    '--driver', str(component), '--output', str(component / 'projection'),
                    '--runtime-config', str(configuration)], check=True, stdout=subprocess.DEVNULL)

@contextmanager
def publish_lock(directory):
    directory.mkdir(parents=True, exist_ok=True, mode=0o700)
    protected_directory(directory)
    descriptor = os.open(directory / '.install.lock', os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
            fail('Invalid selector publication lock')
        fcntl.flock(descriptor, fcntl.LOCK_EX)
        yield
    finally:
        os.close(descriptor)

def runtime_key(identity):
    return hashlib.sha256(identity.encode('utf-8')).hexdigest()


def qualified_selector(proof, engine, runtime_id, *, allow_fixture=False):
    evidence = proof.document()
    if not allow_fixture and evidence.get('syntheticInstallerFixtureOnly') is True:
        fail('An installer fixture cannot provision a real Wine driver')
    selected = evidence.get('selector')
    checks = evidence.get('checks', {})
    if (evidence.get('passed') is not True or not isinstance(checks, dict)
            or checks.get('firstRealFrameReachedReady') is not True or not isinstance(selected, dict)):
        fail('A matching actual Ready frontend proof is required')
    if checks.get('noSecondVisibleProducerWindow') is not True:
        fail('A matching metadata audit without a second visible producer window is required')
    if selected.get('capabilities') == ['window-session-v1'] and checks.get('windowSessionLifecycle') is not True:
        fail('Window sessions require a real GDI/dialog/renderer lifecycle proof')
    if engine not in HOSTED_ENGINES or selected.get('engine') != engine or selected.get('runtimeID') != runtime_id:
        fail('Frontend proof belongs to another engine/runtime')
    return evidence, selected


def stage_bundled_hosting(runtime_root, proofs, *, base_config_sha=None):
    """Validate live evidence at packaging time and copy its exact driver bytes."""
    config = FileSnapshot.capture(runtime_root / 'runtime.json')
    document = load_runtime_document(config.path)
    identity = document['runtimeID']
    engines = {}
    for raw_proof in proofs:
        proof = FileSnapshot.capture(raw_proof)
        selector = proof.document().get('selector')
        engine = selector.get('engine') if isinstance(selector, dict) else None
        evidence, selected = qualified_selector(proof, engine, identity)
        if engine in engines:
            fail('Duplicate Wine hosting proof for ' + engine)
        qualifier_config = record_snapshot(evidence.get('runtimeConfiguration'))
        # Adding WineCX/GPTK leaves the independent Wine providers intact.
        # Their proofs may bind to the exact configuration before that addition.
        reuses_base_proof = engine != 'd3dMetal' and qualifier_config.sha256 == base_config_sha
        if qualifier_config.sha256 != config.sha256 and not reuses_base_proof:
            fail('Bundle Wine configuration differs from the configuration used to qualify the driver')
        origin_name = 'derivation-manifest.json'
        if FileSnapshot.capture(runtime_root / origin_name).sha256 != FileSnapshot.capture(
                qualifier_config.path.parent / origin_name).sha256:
            fail('Bundled Wine contents derive from a different installed runtime')
        qualified = load_runtime_document(qualifier_config.path)
        from_launcher = engine_path(qualified, 'engineWineBinaries', engine, 'wine')
        to_launcher = engine_path(document, 'engineWineBinaries', engine, 'wine')
        projection = validate_projection(selected, runtime=from_launcher.parent.parent,
                                         configuration=qualifier_config)
        if projection.get('dependencyRoot') != str(Path(qualified['sourceDependencyPrefix']).resolve()) or (
                projection.get('vulkanRoot') != str(Path(qualified['vulkanLibrary']).resolve().parent)):
            fail('Frontend projection used different runtime dependencies')
        from_server = engine_path(qualified, 'engineWineServers', engine, 'wineServer')
        to_server = engine_path(document, 'engineWineServers', engine, 'wineServer')
        for field, original, bundled in (('runtimeLauncher', from_launcher, to_launcher),
                                         ('wineserver', from_server, to_server)):
            if selected[field] != FileSnapshot.capture(original, executable=True).record() or (
                    FileSnapshot.capture(bundled, executable=True).sha256 != selected[field]['sha256']):
                fail('Bundled Wine provider differs from the qualified provider')
        for field in ('sourceDependencyPrefix', 'vulkanLibrary'):
            if Path(document[field]).resolve().relative_to(runtime_root.resolve()) != (
                    Path(qualified[field]).resolve().relative_to(qualifier_config.path.parent)):
                fail('Bundled Wine dependencies differ from the qualified runtime layout')
        source = from_launcher.parent.parent
        bundled = to_launcher.parent.parent
        replaced_drivers = {'lib/wine/' + driver for driver in DRIVERS}
        for entry in projection['entries']:
            relative = entry['path']
            if relative in replaced_drivers:
                continue
            actual = (bundled / relative).resolve(strict=True)
            original = (source / relative).resolve(strict=True)
            if (not actual.is_relative_to(bundled) or not original.is_relative_to(source)
                    or (actual.relative_to(bundled) != original.relative_to(source))):
                fail('Bundled Wine projection differs from the qualified provider')
            if 'sha256' in entry and FileSnapshot.capture(actual).sha256 != entry['sha256']:
                fail('Bundled Wine projection file differs from the qualified provider: ' + relative)
        if engine == 'd3dMetal':
            bootstrap = document['engineBootstrap32Dirs'][engine]
            qualified_bootstrap = qualified['engineBootstrap32Dirs'][engine]
            if (runtime_inventory(bundled / 'lib/external') != runtime_inventory(source / 'lib/external')
                    or runtime_inventory(bootstrap) != runtime_inventory(qualified_bootstrap)):
                fail('Bundled GPTK assets differ from the qualified Apple provider')
        relative = Path('WineHosting') / engine
        target = runtime_root / relative
        artifacts = {'bridge': relative / 'bridge.dylib', 'proof': relative / 'proof.json'}
        for field, destination in (('driver', target / 'driver-stage' / DRIVERS[0]),
                                   ('driverPE', target / 'driver-stage' / DRIVERS[1]),
                                   ('bridge', runtime_root / artifacts['bridge']),
                                   ('proof', runtime_root / artifacts['proof'])):
            item = proof if field == 'proof' else record_snapshot(selected[field])
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(item.path, destination)
            item.revalidate()
            if FileSnapshot.capture(destination).sha256 != item.sha256:
                fail('Wine hosting artifact changed during packaging')
        qualifier_config.revalidate()
        engines[engine] = dict(driver=str(relative), **{field: str(path) for field, path in artifacts.items()})
        if qualifier_config.sha256 != config.sha256:
            engines[engine]['qualifiedConfigurationSHA256'] = qualifier_config.sha256
    config.revalidate()
    private(runtime_root / 'wine-hosting-package.json',
            {'schema': 2, 'runtimeID': identity, 'configurationSHA256': config.sha256, 'engines': engines})
    return sorted(engines)


def provision(runtime_config, state_root, engine, runtime_id, *, installer=None):
    """Provision exclusively from artifacts with matching native frontend proof."""
    configuration = FileSnapshot.capture(runtime_config)
    config = load_runtime_document(configuration.path)
    if config.get('runtimeID') != runtime_id:
        fail('The active Wine runtime changed before driver provisioning')
    state = canonical(state_root, directory=True)
    cached_root = state / 'Components/WineHosting/Packages' / runtime_key(runtime_id)
    in_bundle = configuration.path.parent == ROOT / 'WineRuntime'
    package_root = cached_root if not in_bundle and cached_root.exists() else configuration.path.parent
    package_root = canonical(package_root, directory=True)
    package = FileSnapshot.capture(package_root / 'wine-hosting-package.json')
    document = package.document()
    if document.get('schema') != (2 if in_bundle else 1) or document.get('runtimeID') != runtime_id:
        fail('Wine hosting package belongs to another runtime')
    engines = document.get('engines')
    entry = engines.get(engine) if isinstance(engines, dict) else None
    if not isinstance(entry, dict):
        fail('This runtime does not include verified Wine hosting artifacts for ' + engine)
    artifact_fields = {'driver', 'bridge', 'proof'}
    qualified_config_sha = entry.get('qualifiedConfigurationSHA256', configuration.sha256)
    if (set(entry) != artifact_fields and
            (not in_bundle or engine == 'd3dMetal' or set(entry) != artifact_fields | {'qualifiedConfigurationSHA256'})):
        fail('Invalid Wine hosting package entry')
    if not digest_valid(qualified_config_sha):
        fail('Invalid Wine hosting proof configuration digest')

    def artifact(name, directory=False):
        relative = relative_path(entry.get(name))
        path = canonical(package_root / relative, directory=directory)
        if not path.is_relative_to(package_root):
            fail('Wine hosting package artifact escapes its package')
        return path

    driver, bridge, proof = artifact('driver', directory=True), artifact('bridge'), artifact('proof')
    if in_bundle:
        frontend = FileSnapshot.capture(ROOT / 'frontend-package.json').document()
        if frontend.get('bundledWineRuntime') is not True or document.get('configurationSHA256') != configuration.sha256:
            fail('Invalid embedded Wine hosting package')
        inventory = {item['path']: item for item in frontend['files']}
        staged = [configuration, package, FileSnapshot.capture(proof), FileSnapshot.capture(bridge)]
        staged += [FileSnapshot.capture(driver / 'driver-stage' / relative) for relative in DRIVERS]
        for item in staged:
            if inventory.get(str(item.path.relative_to(ROOT)), {}).get('sha256') != item.sha256:
                fail('Embedded Wine hosting artifact differs from the app inventory')
        for item in staged:
            item.revalidate()
    launcher = engine_path(config, 'engineWineBinaries', engine, 'wine')
    components = state / 'RuntimeComponents/WineHosting'
    with publish_lock(components):
        configuration.revalidate()
        package.revalidate()
        return (installer or install)(argparse.Namespace(
            runtime_config=configuration.path, driver=driver, bridge=bridge, proof=proof,
            runtime=launcher.parent.parent, engine=engine, state_root=state,
            component_root=components, install=True, require_production_proof=True,
            bundle_package_sha256=package.sha256 if in_bundle else None,
            qualified_configuration_sha256=qualified_config_sha))


def install(arguments, *, projector=project_runtime, copier=shutil.copy2):
    if arguments.engine not in HOSTED_ENGINES:
        fail('Unsupported graphics engine')
    if arguments.install and arguments.state_root is None:
        fail('--install requires an explicit application data root')
    configuration = FileSnapshot.capture(arguments.runtime_config)
    config = load_runtime_document(configuration.path)
    configuration.revalidate()
    proof = FileSnapshot.capture(arguments.proof)
    bundle_package_sha256 = getattr(arguments, 'bundle_package_sha256', None)
    relocated = bundle_package_sha256 is not None
    evidence, selected = qualified_selector(proof, arguments.engine, config.get('runtimeID'),
                                            allow_fixture=not getattr(arguments, 'require_production_proof', False))
    expected_config = evidence.get('runtimeConfiguration') or {}
    qualified_config_sha = getattr(arguments, 'qualified_configuration_sha256', configuration.sha256)
    if (expected_config.get('sha256') != qualified_config_sha if relocated else expected_config != configuration.record()):
        fail('A frontend proof for this exact runtimeConfiguration path and SHA is required')
    runtime = canonical(arguments.runtime, directory=True)
    stage = canonical(arguments.driver, directory=True) / 'driver-stage'
    validate_stage(stage)
    selected_launcher = engine_path(config, 'engineWineBinaries', arguments.engine, 'wine')
    selected_server = engine_path(config, 'engineWineServers', arguments.engine, 'wineServer')
    if (runtime / 'bin/ready-wine').resolve(strict=True) != selected_launcher or selected_launcher.parent.parent != runtime:
        fail('Runtime provider does not match the selected graphics engine')
    if (runtime / 'bin/wineserver').resolve(strict=True) != selected_server:
        fail('Wineserver belongs to a different selected provider')
    inputs = {'configuration': configuration, 'proof': proof,
              'runtimeLauncher': FileSnapshot.capture(selected_launcher, executable=True),
              'wineserver': FileSnapshot.capture(selected_server, executable=True),
              'driver': FileSnapshot.capture(stage / DRIVERS[0]),
              'driverPE': FileSnapshot.capture(stage / DRIVERS[1]),
              'bridge': FileSnapshot.capture(arguments.bridge),
              'recipe': FileSnapshot.capture(ROOT / 'Recipes/WineHosting/build_projection.py'),
              'pathResolver': FileSnapshot.capture(ROOT / 'Scripts/ready_runtime_document.py'),
              'layoutContract': FileSnapshot.capture(ROOT / 'Scripts/runtime_install_layout.py')}
    for relative in CORE:
        inputs[relative] = FileSnapshot.capture(runtime / relative, executable=relative.endswith('/wine'))
    if not isinstance(config.get('runtimeID'), str) or not config['runtimeID']:
        fail('Runtime identity is missing')
    dependency = canonical(config['sourceDependencyPrefix'], directory=True)
    inputs['vulkanLibrary'] = FileSnapshot.capture(config['vulkanLibrary'])
    for field in ('runtimeLauncher', 'wineserver'):
        if (selected.get(field, {}).get('sha256') != inputs[field].sha256 if relocated
                else selected.get(field) != inputs[field].record()):
            fail('Frontend proof belongs to another selected provider')
    for field in ('driver', 'driverPE', 'bridge'):
        if selected.get(field, {}).get('sha256') != inputs[field].sha256:
            fail('Frontend proof does not match the requested driver/bridge bytes')
    if selected.get('wineExecutable', {}).get('sha256') != inputs['lib/wine/x86_64-unix/wine'].sha256:
        fail('Frontend proof does not match the actual Unix Wine loader')
    if not relocated:
        proven_manifest = validate_projection(selected, runtime=runtime, configuration=configuration)
        if proven_manifest.get('dependencyRoot') != str(dependency) or proven_manifest.get('vulkanRoot') != str(inputs['vulkanLibrary'].path.parent):
            fail('Frontend projection used different runtime dependencies')
    identity_inputs = {'schema': 2, 'engine': arguments.engine, 'runtimeID': config['runtimeID'],
                       'runtimeRoot': str(runtime), 'dependencyRoot': str(dependency),
                       'files': {key: value.record() for key, value in sorted(inputs.items()) if key != 'proof'}}
    if selected.get('capabilities'):identity_inputs['capabilities']=selected['capabilities']
    if relocated:
        identity_inputs['bundlePackageSHA256'] = bundle_package_sha256
    version = hashlib.sha256(json.dumps(identity_inputs, sort_keys=True, separators=(',', ':')).encode()).hexdigest()[:24]
    component_root = Path(arguments.component_root).resolve()
    if component_root.is_relative_to(runtime) or component_root.is_relative_to(stage) or (config.get('pathFormat') == 'runtime-relative-v1' and component_root.is_relative_to(configuration.path.parent)):
        fail('Component destination would modify an input runtime/driver')
    component_root.mkdir(parents=True, exist_ok=True, mode=0o700)
    protected_directory(component_root)
    component = component_root / ('wine-hosted-' + version)
    cached = component.exists()
    if cached:
        protected_directory(component)
        candidate = component / 'selector.json'
        if not candidate.is_file():
            fail('Incomplete existing candidate preserved for inspection')
        cached_selector = FileSnapshot.capture(candidate)
        selector = cached_selector.document()
        cached_identity = FileSnapshot.capture(component / 'identity.json')
        cached_evidence = FileSnapshot.capture(component / 'evidence.json')
        if cached_identity.document() != identity_inputs:
            fail('Cached version identity changed; preserved for inspection')
        prior_evidence = cached_evidence.document()
        if prior_evidence.get('schema') != 2 or prior_evidence.get('engine') != arguments.engine or prior_evidence.get('runtimeConfiguration') != configuration.record():
            fail('Cached version evidence scope changed; preserved for inspection')
        cache_metadata = (cached_selector, cached_identity, cached_evidence)
    else:
        cache_metadata = ()
        component.mkdir(mode=0o700)
        for relative, field in zip(DRIVERS, ('driver', 'driverPE')):
            destination = component / 'driver-stage' / relative
            destination.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
            copier(inputs[field].path, destination)
            destination.chmod(0o444)
            if FileSnapshot.capture(destination).sha256 != inputs[field].sha256:
                fail('Copied driver changed during staging; candidate preserved')
        bridge = component / 'libReadyWineHostedBridge.dylib'
        copier(inputs['bridge'].path, bridge)
        bridge.chmod(0o444)
        if FileSnapshot.capture(bridge).sha256 != inputs['bridge'].sha256:
            fail('Copied bridge changed during staging; candidate preserved')
        for snapshot in inputs.values():
            snapshot.revalidate()
        projector(inputs['recipe'].path, runtime, component, configuration.path)
        manifest_path = component / 'projection/runtime-overlay.json'
        manifest = FileSnapshot.capture(manifest_path).document()
        selector = {'schema': 1, 'engine': arguments.engine, 'runtimeID': config['runtimeID'], 'architectures': ['x86_64'],
                    'runtimeLauncher': inputs['runtimeLauncher'].record(), 'wineserver': inputs['wineserver'].record(),
                    'driver': FileSnapshot.capture(component / 'driver-stage' / DRIVERS[0]).record(),
                    'driverPE': FileSnapshot.capture(component / 'driver-stage' / DRIVERS[1]).record(),
                    'bridge': FileSnapshot.capture(bridge).record(),
                    'runtimeOverlay': FileSnapshot.capture(manifest_path).record(),
                    'launcher': manifest.get('launcher'), 'wineExecutable': manifest.get('wineExecutable')}
        if selected.get('capabilities'):selector['capabilities']=selected['capabilities']
        if relocated:
            selector['bundlePackageSHA256'] = bundle_package_sha256
    if selector.get('capabilities',[])!=selected.get('capabilities',[]):
        fail('Cached selector belongs to another window-session capability')
    if selector.get('bundlePackageSHA256') != bundle_package_sha256:
        fail('Cached selector belongs to another embedded Wine hosting package')
    if selector.get('engine') != arguments.engine or selector.get('runtimeID') != config['runtimeID']:
        fail('Cached selector belongs to a different engine/runtime')
    for field in ('runtimeLauncher', 'wineserver'):
        if selector.get(field) != inputs[field].record():
            fail('Cached selector belongs to a different selected provider')
    for field in ('driver', 'driverPE', 'bridge'):
        if selector.get(field, {}).get('sha256') != inputs[field].sha256:
            fail('Cached driver/bridge no longer matches the verified inputs')
    if selector.get('wineExecutable', {}).get('sha256') != inputs['lib/wine/x86_64-unix/wine'].sha256:
        fail('Cached Unix Wine loader no longer matches the verified input')
    built_manifest = validate_projection(selector, runtime=runtime, configuration=configuration, component=component)
    if built_manifest.get('dependencyRoot') != str(dependency) or built_manifest.get('vulkanRoot') != str(inputs['vulkanLibrary'].path.parent):
        fail('Built projection used different runtime dependencies')
    for snapshot in inputs.values():
        snapshot.revalidate()
    for snapshot in cache_metadata:
        snapshot.revalidate()
    # Candidate metadata and active pointer are written only after all checks.
    if not cached:
        private(component / 'identity.json', identity_inputs)
        private(component / 'evidence.json', {'schema': 2, 'engine': arguments.engine,
                'sourceFrontendProof': proof.record(), 'runtimeConfiguration': configuration.record(),
                'scope': 'Matching actual Ready frontend evidence; byte-identical relocated code, no new game benchmark.'})
        private(component / 'selector.json', selector)
    if arguments.install:
        state_root = canonical(arguments.state_root, directory=True)
        if state_root.stat().st_mode & 0o077:
            fail('Application data root must be private and owned')
        destination = state_root / 'Components/WineHosting' / arguments.engine / 'selected.json'
        with publish_lock(destination.parent):
            # A concurrent installer may have held the pointer lock. Recheck
            # before saving its current selector and publishing ours atomically.
            for snapshot in (*inputs.values(), *cache_metadata):
                snapshot.revalidate()
            validate_projection(selector, runtime=runtime, configuration=configuration, component=component)
            if destination.exists() or destination.is_symlink():
                previous = FileSnapshot.capture(str(destination), exact=True).document()
                private(destination.with_name('previous-' + str(time.time_ns()) + '.json'), previous)
            catalog = destination.parent / 'Runtimes'
            catalog.mkdir(mode=0o700, exist_ok=True)
            protected_directory(catalog)
            runtime_selection = catalog / (runtime_key(config['runtimeID']) + '.json')
            if runtime_selection.exists() or runtime_selection.is_symlink():
                FileSnapshot.capture(str(runtime_selection), exact=True)
            private(runtime_selection, selector)
            private(destination, selector)
    return {'staged': True, 'cached': cached, 'installed': arguments.install,
            'component': str(component), 'selector': str(component / 'selector.json'),
            'evidenceSHA256': proof.sha256, 'runtimeConfiguration': configuration.record(),
            'authenticatedSteamGame': False}

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('driver', 'bridge', 'runtime', 'runtime-config', 'component-root', 'proof'):
        parser.add_argument('--' + name, type=Path, required=name == 'runtime-config')
    parser.add_argument('--engine', choices=HOSTED_ENGINES, required=True)
    parser.add_argument('--state-root', type=Path)
    parser.add_argument('--install', action='store_true')
    parser.add_argument('--provision', metavar='RUNTIME_ID')
    args = parser.parse_args()
    if args.provision and not args.state_root:
        parser.error('--provision requires --state-root')
    if not args.provision and not all((args.driver, args.bridge, args.runtime, args.component_root, args.proof)):
        parser.error('manual installation requires --driver, --bridge, --runtime, --component-root and --proof')
    try:
        result = provision(args.runtime_config, args.state_root, args.engine, args.provision) if args.provision else install(args)
        print(json.dumps(result))
    except (InstallFailure, OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        raise SystemExit(str(error))

if __name__ == '__main__':
    main()

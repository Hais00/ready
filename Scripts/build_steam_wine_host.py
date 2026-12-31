#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Stage and verify the C++ Steam Wine worker and the native guardian.
The installer binds the selected Wine pair to separately supplied Valve client libraries.
"""
import argparse,hashlib,json,os,shutil,struct,subprocess,tempfile,uuid
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
def sha(p):
    digest=hashlib.sha256()
    with p.open('rb') as stream:
      for block in iter(lambda:stream.read(1024*1024),b''):digest.update(block)
    return digest.hexdigest()

def native_worker_record(executable, architecture="x86_64"):
    """Pin the exact machine and optional-header pair for the selected PE worker."""
    if architecture not in ("x86_64","x86"): raise ValueError("Unsupported Steam worker")
    machine, magic = (0x8664,0x20b) if architecture == "x86_64" else (0x14c,0x10b)
    if (not executable.is_absolute() or executable.is_symlink() or not executable.is_file()
            or executable.resolve(strict=True) != executable or executable.name != 'ReadySteamHost.exe'
            or not 128 <= executable.stat().st_size <= 256 * 1024 * 1024):
        raise ValueError('Missing, linked or unexpected native Steam worker')
    with executable.open('rb') as handle:
        header = handle.read(64)
        if len(header) != 64 or header[:2] != b'MZ':
            raise ValueError('Expected a PE Steam worker')
        offset = struct.unpack_from('<I', header, 60)[0]
        if not 64 <= offset <= executable.stat().st_size - 26:
            raise ValueError('Invalid native Steam worker header')
        handle.seek(offset)
        pe = handle.read(26)
    if (len(pe) != 26 or pe[:4] != b'PE\x00\x00' or struct.unpack_from('<H', pe, 4)[0] != machine
            or struct.unpack_from('<H', pe, 22)[0] & 0x2002 != 2 or struct.unpack_from('<H', pe, 24)[0] != magic):
        raise ValueError('The native Steam worker does not match the selected architecture')
    return {'schema': 1, 'kind': 'ready-steam-wine-cpp-worker-v1', 'architecture': architecture,
            'protocol': 1, 'path': f'native/{architecture}/ReadySteamHost.exe', 'sha256': sha(executable)}


def native_worker(root, architecture):
    """Validate both members against each other and the sealed frontend inventory."""
    if architecture not in ('x86_64','x86'): return None
    directory = root / 'native' / architecture
    if not os.path.lexists(directory):
        return None
    image = directory / 'ReadySteamHost.exe'
    record = directory / 'worker.json'
    if record.is_symlink() or not record.is_file() or record.resolve(strict=True) != record or record.stat().st_size > 4096:
        raise ValueError('Invalid native Steam worker receipt')
    expected = native_worker_record(image, architecture)
    if json.loads(record.read_bytes()) != expected:
        raise ValueError('Native Steam worker receipt mismatch')
    package = root.parent.parent / 'frontend-package.json'
    if not package.is_file() or package.is_symlink() or root != package.parent / 'Build/ReadySteamWineHost':
        raise ValueError('Native Steam worker requires a packaged frontend')
    inventory = json.loads(package.read_bytes())['files']
    for path in (image, record):
        name = path.relative_to(package.parent).as_posix()
        items = [item for item in inventory if item['path'] == name]
        if len(items) != 1 or items[0]['size'] != path.stat().st_size or items[0]['sha256'] != sha(path):
            raise ValueError('Native Steam worker is not covered by the frontend inventory')
    return image


def runtime_selection_key(wine,server):
    wine=Path(wine).resolve(strict=True);server=Path(server).resolve(strict=True)
    fields=['ready-steam-wine-runtime-location-v2',str(wine),sha(wine),str(server),sha(server)]
    return hashlib.sha256('\0'.join(fields).encode('utf-8')).hexdigest()
def component_identity(*,architecture,host_files,guardian,runtime,client,wine,server,dependency_root,vulkan_root):
    # External references are location-bound; own copied artifacts use their
    # basename/content because their final path is derived from this identity.
    def external(path):
      path=Path(path).resolve(strict=True);return {'path':str(path),'sha256':sha(path)}
    client_names=['steamclient64.dll','tier0_s64.dll','vstdlib_s64.dll']if architecture=='x86_64'else['steamclient.dll','tier0_s.dll','vstdlib_s.dll']
    document={'kind':'ready-steam-wine-component-location-v2','architecture':architecture,
      'hostFiles':{Path(p).name:sha(Path(p))for p in sorted(host_files)},'guardianSHA256':sha(Path(guardian)),
      'workerKind':'native-pe-v1',
      'clientRoot':str(Path(client).resolve(strict=True)),'clientFiles':{name:sha(Path(client)/name)for name in client_names},'wine':external(wine),'wineserver':external(server),
      'dependencyRoot':str(Path(dependency_root).resolve(strict=True)),'vulkanRoot':str(Path(vulkan_root).resolve(strict=True)),
      'builderSHA256':sha(Path(__file__))}
    return hashlib.sha256(json.dumps(document,sort_keys=True,separators=(',',':'),ensure_ascii=False).encode('utf-8')).hexdigest()[:20]
def publish_selection(base,runtime_base,manifest):
    digest=sha(manifest)
    for parent in (runtime_base,base):
      value={'schema':1,'kind':'ready-steam-wine-host-selection-v1','manifestPath':str(manifest.relative_to(parent)),'manifestSHA256':digest}
      temporary=parent/('selection-'+uuid.uuid4().hex+'.json');private_json(temporary,value);os.replace(temporary,parent/'selected.json')
def private_json(path,data):
    path.parent.mkdir(mode=0o700,parents=True,exist_ok=True)
    fd=os.open(path,os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW,0o600)
    with os.fdopen(fd,'w')as f:json.dump(data,f,indent=2,sort_keys=True);f.write('\n');f.flush();os.fsync(f.fileno())
def client_abi(client,architecture):
    names=['steamclient64.dll','tier0_s64.dll','vstdlib_s64.dll']if architecture=='x86_64'else['steamclient.dll','tier0_s.dll','vstdlib_s.dll']
    maps=[json.loads((ROOT/'Windows/Ready.SteamHost'/name).read_text())for name in ['steam-client-abi.json','steam-probe-abi.json']]
    client_hashes={name:sha(client/name) for name in names}
    matched=[m for m in maps if all(client_hashes[name]==m['files'][name] for name in names)]
    if len(matched)!=1:raise SystemExit('Provider must match exactly one pinned upstream ABI map')
    bits=64 if architecture=='x86_64' else 32
    image=next(image for image in matched[0]['images'] if image['bits']==bits and image['sha256']==client_hashes[names[0]])
    cached_slots={method['slot'] for table in image['tables'] if table['class']=='IClientUserMap' for method in table['methods']}
    return names,bits,bits==64 and {49,50}.issubset(cached_slots)

def build_guardian(guardian):
    guardian.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.guardian-', dir=guardian.parent) as temp:
        candidate = Path(temp) / guardian.name
        subprocess.run(['/usr/bin/clang', '-arch', 'arm64', '-O2', '-Wall', '-Wextra',
                        str(ROOT / 'Scripts/steam_wine_guardian.c'), '-o', str(candidate)], check=True)
        os.replace(candidate, guardian)
    return guardian


def install_component(*,runtime,client,wine_config,state_root,architecture,out,guardian,wine_binary=None,wine_server=None):
    from ready_runtime_document import load_runtime_document
    client=client.resolve(strict=True)
    cfg = load_runtime_document(wine_config)
    in_process = cfg.get('graphicsPolicy') == 'ready-engine-v1'
    wine = (wine_binary or Path(cfg['wine' if in_process else 'wineBinary'])).resolve(strict=True)
    server = (wine_server or Path(cfg['wineServer'])).resolve(strict=True)
    names,bits,cached_login=client_abi(client,architecture)
    base=state_root.resolve(strict=True)/'Components/SteamWineHost'/architecture;base.mkdir(mode=0o700,parents=True,exist_ok=True)
    if in_process:
        engine = wine.parents[2]
        dependency_root = engine / 'Contents/Resources/Engine/wine'
        vulkan_root = engine / 'Contents/Frameworks'
        if (engine.suffix != '.app' or wine != engine / 'Contents/MacOS/ReadyEngine'
                or server != dependency_root / 'bin/wineserver' or wine != Path(cfg['wine'])
                or server != Path(cfg['wineServer'])):
            raise ValueError('The selected Wine pair must belong to the same ReadyEngine bundle')
        protocol = subprocess.check_output([str(guardian), '--game-lifetime-protocol'], text=True, timeout=5).strip()
        if protocol != '2':
            raise ValueError('The Steam guardian is missing its game lifetime barrier')
        runtime_roots = [engine]
    else:
        dependency_root = Path(cfg['sourceDependencyPrefix']).resolve(strict=True)
        vulkan_root = Path(cfg['vulkanLibrary']).resolve(strict=True).parent
        runtime_roots = [wine.parent.parent, dependency_root, vulkan_root]
    native = native_worker(out.parent, architecture)
    if native is None: raise ValueError('Missing signed ReadySteamHost.exe receipt')
    native_hash = sha(native)
    host_files = [native]
    identity=component_identity(architecture=architecture,host_files=host_files,guardian=guardian,runtime=runtime,client=client,wine=wine,server=server,dependency_root=dependency_root,vulkan_root=vulkan_root)
    runtime_key=runtime_selection_key(wine,server)
    runtime_base=base/'runtimes'/runtime_key;runtime_base.mkdir(mode=0o700,parents=True,exist_ok=True)
    version=runtime_base/('version-'+identity)
    if version.exists():
      manifest=version/'binding.json';m=json.loads(manifest.read_text())
      if native is not None:
        selected = {'path': str(version / native.name), 'sha256': native_hash}
        if (m['assets'].get('nativeHost') != selected or selected not in m['files']
                or (version / native.name).resolve(strict=True) != version / native.name):
            raise ValueError('Cached Steam worker differs from the packaged native worker')
      for item in list(m['assets'].values())+m['files']:
        if sha(Path(item['path']))!=item['sha256']:raise SystemExit('Existing selected component changed; preserved for inspection')
      publish_selection(base,runtime_base,manifest)
      return {'installed':True,'cached':True,'authenticated':False,'manifest':str(manifest)}
    asset_paths={'guardian':version/guardian.name,'client':client/names[0],'wine':wine,'wineserver':server}
    if native is not None:
        asset_paths['nativeHost'] = version / native.name
    all_files=[client/n for n in names]
    files=[]
    for file in all_files:
      if file.is_symlink():raise SystemExit('Symlink in selected runtime inventory')
      if file.is_file():files.append({'path':str(file),'sha256':sha(file)})
    roots = [version, client, *runtime_roots]
    roots=list(dict.fromkeys(str(r)for r in roots))
    login_policies=['credentials-v1']
    if bits==64:login_policies+=['distinct-logon-instance-v1','resident-reactivation-v1','resident-platform-parking-v1']
    if cached_login:login_policies+=['cached-first-candidate-v1','cached-first-revision-v1']
    manifest=version/'binding.json'
    with tempfile.TemporaryDirectory(prefix='.component-',dir=runtime_base) as temporary:
      staged=Path(temporary)/'version';staged.mkdir(mode=0o700)
      (staged/'reserved').mkdir(mode=0o700)  # empty compatibility mount for older Linux hosts
      for file in host_files+[guardian]:
        copy=staged/file.name;shutil.copy2(file,copy);copy.chmod(0o555 if file == guardian or file == native else 0o444)
        if file == native and (sha(copy) != native_hash or native_worker(out.parent, architecture) != native):
            raise ValueError('Native Steam worker changed while staging')
        files.append({'path':str(version/file.name),'sha256':sha(copy)})
      assets={key:{'path':str(path),'sha256':sha(staged/path.name if path.parent==version else path)}for key,path in asset_paths.items()}
      private_json(staged/'binding.json',{'schema':1,'kind':'ready-steam-wine-host-binding-v1','architecture':architecture,'upstreamCommit':'f75720b','loginPolicies':login_policies,'guardianProtocol':2 if in_process else 1,'assets':assets,'files':files,'readRoots':roots,'dependencyRoot':str(dependency_root),'vulkanRoot':str(vulkan_root)})
      staged.rename(version)
    publish_selection(base,runtime_base,manifest)
    return {'installed':True,'authenticated':False,'selection':str(base/'selected.json'),'manifestSHA256':sha(manifest)}

def main():
    parser = argparse.ArgumentParser(description="Stage ReadySteam's native Windows worker and guardian")
    parser.add_argument("--worker", type=Path, required=True)
    parser.add_argument("--build-root", type=Path, required=True)
    parser.add_argument("--architecture", choices=["x86_64","x86"], default="x86_64")
    args = parser.parse_args()
    record = native_worker_record(args.worker,args.architecture)
    destination = args.build_root / record["path"]
    destination.parent.mkdir(exist_ok=True, parents=True)
    shutil.copy2(args.worker,destination)
    destination.with_name("worker.json").write_text(json.dumps(record)+"\n")
    build_guardian(args.build_root / "ready-steam-wine-guardian")

if __name__ == "__main__": main()

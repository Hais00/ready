#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tiny immutable runtime projection: copied loader/ntdll + pinned links, not GB copies."""
import argparse,pathlib,json,hashlib,shutil,shlex,re,os,sys
p=argparse.ArgumentParser();p.add_argument('--runtime',type=pathlib.Path,required=True);p.add_argument('--driver',type=pathlib.Path,required=True);p.add_argument('--output',type=pathlib.Path,required=True);p.add_argument('--runtime-config',type=pathlib.Path);a=p.parse_args();runtime=a.runtime.resolve();driver=a.driver.resolve();out=a.output.resolve()
if out.exists():raise RuntimeError('output must not exist')
launcher=runtime/'bin/ready-wine'
config_record=None
if a.runtime_config:
    # Resolve through the shared runtime-relative contract, independently of cwd.
    sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[2]/'Scripts'))
    from ready_runtime_document import load_runtime_document
    config_path=a.runtime_config.resolve(strict=True)
    cfg=load_runtime_document(config_path)
    selected=[cfg.get('wine'),*(cfg.get('engineWineBinaries') or {}).values()]
    allowed={pathlib.Path(value).resolve(strict=True) for value in selected if value}
    if launcher.resolve(strict=True) not in allowed:raise RuntimeError('runtime wrapper is not selected by the runtime document')
    deps=pathlib.Path(cfg['sourceDependencyPrefix']).resolve(strict=True)
    library=pathlib.Path(cfg['vulkanLibrary']).resolve(strict=True)
    vulkan=library.parent
    if not deps.is_dir() or not (deps/'lib').is_dir() or not library.is_file():raise RuntimeError('configured runtime dependencies are unavailable')
    config_record={'path':str(config_path),'sha256':hashlib.sha256(config_path.read_bytes()).hexdigest()}
else:
    text=launcher.read_text();match=re.search(r"^READY_BASE='([^']+)'$",text,re.M)
    if not match:raise RuntimeError('unknown runtime dependency wrapper; use --runtime-config for installed runtimes')
    base=pathlib.Path(match[1]);deps=base/'dependency-root';vulkan=base/'vulkan'
out.mkdir();overlay=out/'runtime-overlay';overlay.mkdir()
copied={'bin/wine','lib/wine/x86_64-unix/wine','lib/wine/x86_64-unix/ntdll.so'}
replaced={'lib/wine/x86_64-unix/winemac.so':driver/'driver-stage/x86_64-unix/winemac.so','lib/wine/x86_64-windows/winemac.drv':driver/'driver-stage/x86_64-windows/winemac.drv'}
expanded={'bin','lib','lib/wine','lib/wine/x86_64-unix','lib/wine/x86_64-windows'}
entries=[]
def sha(path):return hashlib.sha256(path.read_bytes()).hexdigest()
def visit(source,dest,rel=''):
 for child in sorted(source.iterdir()):
  key=rel+'/'+child.name if rel else child.name;target=dest/child.name
  if key in expanded:
   target.mkdir();visit(child,target,key)
  elif key in copied:
   shutil.copy2(child,target);entries.append({'path':key,'type':'copy','source':str(child.resolve()),'sha256':sha(target)})
  else:
   original=replaced.get(key,child.resolve());target.symlink_to(original,target_is_directory=original.is_dir());record={'path':key,'type':'symlink','target':str(original),'targetKind':'directory' if original.is_dir() else 'file'}
   if original.is_file():record['sha256']=sha(original)
   entries.append(record)
visit(runtime,overlay)
wrapper=out/'ready-wine-hosted'
external=runtime/'lib/external'
apple_environment=('export DYLD_FRAMEWORK_PATH='+shlex.quote(str(external))+'\n'+
 'export CX_APPLEGPTK_LIBD3DSHARED_PATH='+shlex.quote(str(external/'libd3dshared.dylib'))+'\n') if (external/'libd3dshared.dylib').is_file() else ''
library_path=(str(external)+':' if apple_environment else '')+str(vulkan)+':'+str(deps/'lib')
wrapper.write_text('#!/bin/sh\n# SPDX-License-Identifier: LGPL-2.1-or-later\nset -eu\n'+
 'export DYLD_LIBRARY_PATH='+shlex.quote(library_path)+'\n'+
 'export DYLD_FALLBACK_LIBRARY_PATH="$DYLD_LIBRARY_PATH"\n'+
 apple_environment+
 'export P11_MODULE_PATH='+shlex.quote(str(deps/'lib/pkcs11'))+'\n'+
 'export P11_PACKAGE_CONFIG_MODULES='+shlex.quote(str(deps/'share/p11-kit/modules'))+'\n'+
 'export P11_SYSTEM_CONFIG_MODULES='+shlex.quote(str(deps/'etc/pkcs11/modules'))+'\n'+
 'export WINEDLLPATH='+shlex.quote(str(driver/'driver-stage'))+'\n'+
 'if [ -n "${READY_WINE_MEDIA_ROOT:-}" ]; then\n'+
 '  export WINEDLLPATH="$READY_WINE_MEDIA_ROOT/wine:$WINEDLLPATH"\n'+
 '  export GST_PLUGIN_PATH_1_0="$READY_WINE_MEDIA_ROOT/dependencies/lib/gstreamer-1.0"\n'+
 '  export GST_PLUGIN_SYSTEM_PATH_1_0="$GST_PLUGIN_PATH_1_0"\n'+
 '  export GST_REGISTRY_FORK=no\n'+
 '  export GST_REGISTRY_1_0="$WINEPREFIX/.ready/gstreamer-registry.bin"\n'+
 'fi\n'+
 'unset DYLD_INSERT_LIBRARIES READY_OVERLAY_LIBRARY\n'+
 'if [ -n "${READY_NATIVE_AUDIT_LIBRARY:-}" ]; then export DYLD_INSERT_LIBRARIES="$READY_NATIVE_AUDIT_LIBRARY"; fi\n'+
 ': "${WINEPREFIX:?An explicit isolated WINEPREFIX is required}"\n'+
 'exec '+shlex.quote(str(overlay/'lib/wine/x86_64-unix/wine'))+' "$@"\n')
wrapper.chmod(0o755)
manifest={'schema':1,'kind':'ready-wine-runtime-overlay','architecture':'x86_64','root':str(overlay),'runtimeRoot':str(runtime),'driverStage':str(driver/'driver-stage'),'entries':entries,'runtimeLauncher':{'path':str(launcher),'sha256':sha(launcher)},'launcher':{'path':str(wrapper),'sha256':sha(wrapper)},'wineExecutable':{'path':str(overlay/'lib/wine/x86_64-unix/wine'),'sha256':sha(overlay/'lib/wine/x86_64-unix/wine')},'noServerWaitOrKill':True}
if config_record:manifest.update(runtimeDocument=config_record,dependencyRoot=str(deps),vulkanRoot=str(vulkan))
(out/'runtime-overlay.json').write_text(json.dumps(manifest,indent=2)+'\n');print(json.dumps({'manifest':str(out/'runtime-overlay.json'),'sha256':sha(out/'runtime-overlay.json'),'entries':len(entries),'copiedBytes':sum((overlay/x).stat().st_size for x in copied),'wineExecutable':manifest['wineExecutable']},indent=2))

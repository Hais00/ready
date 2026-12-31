#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Build a portability opt-in against the pinned Apple-compatible WineCX ABI.

The original source, configured build, installed engines and Apple components
are read-only. Only an owned configured-build copy and copied C source change.
"""
import argparse,difflib,hashlib,json,os,subprocess
from pathlib import Path
def sha(path):return hashlib.sha256(path.read_bytes()).hexdigest()
def main():
    p=argparse.ArgumentParser();p.add_argument('--source',type=Path,required=True);p.add_argument('--configuration',type=Path,required=True);p.add_argument('--output',type=Path,required=True);a=p.parse_args()
    source=a.source.resolve(strict=True);configuration=a.configuration.resolve(strict=True)
    if a.output.exists():raise ValueError('A new immutable build directory is required')
    if (source/'VERSION').read_text().strip()!='Wine version 11.19':raise ValueError('The WineCX ABI/version must be reviewed before changing the source pin')
    a.output.mkdir(mode=0o700);(a.output/'source').symlink_to(source,target_is_directory=True)
    subprocess.run(['/bin/cp','-cR',str(configuration/'build'),str(a.output/'build')],check=True)
    adapted=a.output/'adapted';adapted.mkdir()
    subprocess.run(['/bin/cp','-cR',str(source/'dlls/win32u'),str(adapted/'win32u')],check=True)
    original=source/'dlls/win32u/vulkan.c';target=adapted/'win32u/vulkan.c';text=original.read_text()
    anchor='    /* VK_KHR_win32_keyed_mutex only requires external memory extensions, but we will use\n'
    if text.count(anchor)!=1:raise ValueError('Wine Vulkan source anchor changed')
    addition='''#ifdef __APPLE__
    if (vulkan_funcs.host_extensions.has_VK_KHR_portability_enumeration)
    {
        instance->obj.extensions.has_VK_KHR_portability_enumeration = 1;
        info->flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#endif

'''
    target.write_text(text.replace(anchor,addition+anchor))
    patch=''.join(difflib.unified_diff(text.splitlines(True),target.read_text().splitlines(True),fromfile='a/dlls/win32u/vulkan.c',tofile='b/dlls/win32u/vulkan.c'))
    (a.output/'winecx-portability.patch').write_text(patch)
    makefile=a.output/'build/Makefile';rules=makefile.read_text();old='../source/dlls/win32u/vulkan.c'
    if old not in rules:raise ValueError('Configured source path changed')
    makefile.write_text(rules.replace(old,'../adapted/win32u/vulkan.c'))
    env=dict(os.environ,PATH='/opt/homebrew/opt/bison/bin:/opt/homebrew/opt/flex/bin:/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/bin:/bin')
    subprocess.run(['/opt/homebrew/bin/gmake','-j2','CFLAGS=-O2 -g0 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0','dlls/win32u/win32u.so'],cwd=a.output/'build',env=env,check=True)
    module=a.output/'build/dlls/win32u/win32u.so'
    report={'schema':1,'wineVersion':'11.19','sourceVersionSHA256':sha(source/'VERSION'),'sourceVulkanSHA256':sha(original),'adaptedVulkanSHA256':sha(target),'module':str(module.resolve()),'moduleSHA256':sha(module),'patchSHA256':sha(a.output/'winecx-portability.patch'),'license':'LGPL-2.1-or-later','originalSourceModified':False,'originalBuildModified':False,'applePayloadIncluded':False,'runtimeExecuted':False}
    (a.output/'report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report))
if __name__=='__main__':main()

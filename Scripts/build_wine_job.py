#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build only Ready's freestanding PE64 job supervisor; no SDK/runtime download."""
import hashlib,json,os,subprocess,tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
def build():
    target=ROOT/'Build/ReadyWineJob.exe';target.parent.mkdir(exist_ok=True)
    dlltool=next((path for path in (Path('/opt/homebrew/opt/llvm/bin/llvm-dlltool'),
                                  Path('/opt/homebrew/opt/llvm@19/bin/llvm-dlltool')) if path.is_file()), None)
    if dlltool is None:
        raise FileNotFoundError('llvm-dlltool is required to build ReadyWineJob')
    with tempfile.TemporaryDirectory(prefix='.ready-wine-job-',dir=target.parent) as raw:
        stage=Path(raw)
        exports={'kernel32':['GetCommandLineW','GetEnvironmentVariableW','GetProcessHeap','HeapAlloc','CreateJobObjectW','SetInformationJobObject','QueryInformationJobObject','AssignProcessToJobObject','TerminateJobObject','CreateProcessW','ResumeThread','WaitForSingleObject','GetExitCodeProcess','TerminateProcess','CloseHandle','Sleep','ExitProcess','GetStdHandle','SetStdHandle','GetFileType','SetHandleInformation','ReadFile','GetLastError','CreateThread','CreateFileW','WriteFile','FlushFileBuffers']}
        exports['kernel32']+=['SetEnvironmentVariableW','GetModuleHandleW','GetProcAddress']
        exports['kernel32']+=['CreateToolhelp32Snapshot','Thread32First','Thread32Next','OpenThread',
            'GetProcessIdOfThread','SetThreadPriority','GetThreadPriority','LocalFree','GetTickCount64']
        libraries=[]
        for name,functions in exports.items():
            definition=stage/(name+'.def');definition.write_text('LIBRARY '+name.upper()+'.dll\nEXPORTS\n'+'\n'.join(functions)+'\n')
            library=stage/(name+'.lib');libraries.append(library)
            subprocess.run([str(dlltool),'-m','i386:x86-64','-d',str(definition),'-l',str(library)],check=True)
        source=ROOT/'SessionHost/ReadyWineJob.c';obj=stage/'job.obj';binary=stage/'ReadyWineJob.exe'
        subprocess.run(['/opt/homebrew/opt/llvm/bin/clang','--target=x86_64-windows','--no-default-config','-std=c11','-ffreestanding','-fno-builtin','-fno-stack-protector','-O2','-Wall','-Wextra','-Werror','-c',str(source),'-o',str(obj)],check=True)
        subprocess.run(['/opt/homebrew/opt/lld/bin/lld-link','/entry:mainCRTStartup','/subsystem:console','/machine:x64','/nodefaultlib','/timestamp:0',str(obj),*map(str,libraries),'/out:'+str(binary)],check=True)
        binary.chmod(0o644);os.replace(binary,target)
        receipt={'schema':1,'kind':'ready-wine-game-job-v1','sourceSHA256':hashlib.sha256(source.read_bytes()).hexdigest(),'binarySHA256':hashlib.sha256(target.read_bytes()).hexdigest(),'license':'GPL-3.0-only','externalRuntimeIncluded':False}
        (target.with_suffix('.json')).write_text(json.dumps(receipt,indent=2)+'\n')
    return target
if __name__=='__main__':print(build())

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Launch the development app through Launch Services, not a CLI child.
Forwards explicitly supplied launch arguments; does not grant privacy access, kill apps or install services.
"""
import argparse,ctypes,hashlib,json,os,pathlib,subprocess,time
ROOT=pathlib.Path(__file__).resolve().parents[1]
def pids(executable):
 lib=ctypes.CDLL('/usr/lib/libproc.dylib');lib.proc_listallpids.argtypes=[ctypes.c_void_p,ctypes.c_int];lib.proc_listallpids.restype=ctypes.c_int;lib.proc_pidpath.argtypes=[ctypes.c_int,ctypes.c_void_p,ctypes.c_uint32];lib.proc_pidpath.restype=ctypes.c_int
 items=(ctypes.c_int*65536)();count=lib.proc_listallpids(items,ctypes.sizeof(items));found=[]
 for pid in items[:max(0,min(count,len(items)))]:
  buffer=ctypes.create_string_buffer(4096)
  if lib.proc_pidpath(pid,buffer,len(buffer))>0:
   path=os.fsdecode(buffer.value)
   if path.endswith('/Contents/MacOS/ready')and pathlib.Path(path).resolve()==executable:found.append(pid)
 return found
def main():
 p=argparse.ArgumentParser();p.add_argument('--app',type=pathlib.Path,default=ROOT/'Build/ready.app');p.add_argument('--runtime-root',type=pathlib.Path);p.add_argument('--tmp-dir',type=pathlib.Path);p.add_argument('--output',type=pathlib.Path);p.add_argument('arguments',nargs=argparse.REMAINDER);a=p.parse_args()
 app=a.app.resolve(strict=True);binary=app/'Contents/MacOS/ready';subprocess.run(['codesign','--verify','--strict',str(app)],check=True,capture_output=True)
 existing=pids(binary)
 if existing:raise SystemExit('Ready is already running; close it normally before launching another instance: '+','.join(map(str,existing)))
 command=['open','-n','--env','READY_PROJECT_ROOT='+str(ROOT)]
 if a.runtime_root:command+=['--env','READY_RUNTIME_ROOT='+str(a.runtime_root.resolve(strict=True))]
 if a.tmp_dir:command+=['--env','TMPDIR='+str(a.tmp_dir.resolve(strict=True))+'/']
 if a.output:
  a.output.parent.mkdir(parents=True,exist_ok=True);stderr=a.output.with_name(a.output.stem+'.stderr'+a.output.suffix)
  for path in [a.output,stderr]:
   fd=os.open(path,os.O_CREAT|os.O_EXCL|os.O_WRONLY,0o600);os.close(fd)
  command+=['--stdout',str(a.output.resolve()),'--stderr',str(stderr.resolve())]
 arguments=a.arguments[1:]if a.arguments[:1]==['--']else a.arguments
 command+=[str(app),'--args',*arguments];subprocess.run(command,check=True)
 deadline=time.monotonic()+20;running=[]
 while time.monotonic()<deadline:
  running=pids(binary)
  if running:break
  time.sleep(.1)
 if len(running)!=1:raise SystemExit('Expected one Ready instance after Launch Services startup')
 # Observe only. No responsibility mutation or private permission API.
 lib=ctypes.CDLL('/usr/lib/system/libquarantine.dylib');f=lib.responsibility_get_pid_responsible_for_pid;f.argtypes=[ctypes.c_int];f.restype=ctypes.c_int
 pid=running[0];owner=f(pid)
 report={'pid':pid,'responsiblePID':owner,'selfResponsible':owner==pid,'launchServices':True,'gamesStartedAutomatically':'--launch-installed-game' in arguments,'appSHA256':hashlib.sha256(binary.read_bytes()).hexdigest()}
 print(json.dumps(report))
if __name__=='__main__':main()

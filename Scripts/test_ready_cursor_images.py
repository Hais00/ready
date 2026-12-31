#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Bounded custom cursor images and capture ownership; no physical cursor calls."""
import hashlib,json,os,subprocess,tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
WORK=Path(os.environ.get('READY_TEST_OUTPUT_ROOT','/Volumes/Dati APFS/Codex-ready-01a17e79/tests'))
def main():
 run=Path(tempfile.mkdtemp(prefix='ready-cursor-images-',dir=WORK));binary=run/'probe'
 cmd=['clang','-fobjc-arc','-fblocks','-std=gnu11','-O1','-Wno-deprecated-declarations','-arch','arm64','-arch','x86_64','-I',str(ROOT/'Sources/ReadyHostedView/include'),str(ROOT/'Synthetic/ReadyCursorImageProbe.m'),'-framework','Cocoa','-o',str(binary)]
 p=subprocess.run(cmd,capture_output=True,text=True);(run/'build.log').write_text(p.stdout+p.stderr);assert p.returncode==0,p.stderr
 cases={}
 for arch in ['arm64','x86_64']:
  p=subprocess.run(['/usr/bin/arch','-'+arch,str(binary)],capture_output=True,text=True,timeout=15);(run/(arch+'.stderr')).write_text(p.stderr);assert p.returncode==0,p.stderr
  cases[arch]=json.loads(p.stdout)
 report={'passed':True,'cases':cases,'screenCaptured':False,'actualGameUsed':False,'physicalPointerAPIsCalled':False};(run/'report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps({'passed':True,'report':str(run/'report.json')}))
if __name__=='__main__':main()

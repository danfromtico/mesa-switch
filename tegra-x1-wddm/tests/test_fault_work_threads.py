#!/usr/bin/env python3
"""Compile the production fault-work lifecycle with a pthread NT substitute."""
from pathlib import Path
import argparse, hashlib, json, subprocess
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--cc',default='clang')
p.add_argument('--out',type=Path,required=True)
a=p.parse_args();root=Path(__file__).resolve().parents[1]
source=(root/'windows/context.c').read_text()
begin=source.index('static VOID queue_fault_work(TG_GPU_CONTEXT_ENGINE *e);')
end=source.index('BOOLEAN TgGpuServiceDeferredFault(TG_GPU_CONTEXT_ENGINE *e)\n{',begin)
a.out.mkdir(parents=True,exist_ok=True)
inc=a.out/'fault-work-production.inc';inc.write_text(source[begin:end])
exe=a.out/'test-fault-work-threads'
cmd=[a.cc,'-std=c11','-O2','-Wall','-Wextra','-Werror','-pthread',
     '-DFAULT_WORK_PRODUCTION_INCLUDE="'+str(inc.resolve())+'"',
     str(root/'tests/test_fault_work_threads.c'),'-o',str(exe)]
subprocess.run(cmd,check=True)
r=subprocess.run([str(exe.resolve())],text=True,capture_output=True,timeout=15)
result={'command':cmd,'source_sha256':hashlib.sha256((root/'windows/context.c').read_bytes()).hexdigest(),
        'fragment_sha256':hashlib.sha256(inc.read_bytes()).hexdigest(),
        'exit_code':r.returncode,'stdout':r.stdout,'stderr':r.stderr,
        'windows_kernel':False,'physical_device':False}
(a.out/'fault-work-threads-result.json').write_text(json.dumps(result,indent=2)+'\n')
print(r.stdout,end='');print(r.stderr,end='');assert r.returncode==0

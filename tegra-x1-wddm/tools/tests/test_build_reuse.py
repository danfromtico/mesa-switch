#!/usr/bin/env python3
"""Exercise the reuse wrapper with real Meson/Ninja compilation and executables."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

HELPER = Path(__file__).resolve().parents[1]
WORKER = r'''
import argparse, hashlib, json, os
from pathlib import Path
import shutil, subprocess, sys
sys.path.insert(0, HELPER)
from build_reuse import add_arguments, run_cached
p=argparse.ArgumentParser()
p.add_argument('--out',type=Path,required=True)
p.add_argument('--bonus',default='0')
p.add_argument('--abi',default='native')
add_arguments(p)
a=p.parse_args()
s=Path(__file__).resolve().parent
if run_cached(a,s,'fixture',a.abi,{'cc':Path(shutil.which('clang')), 'dependency':s/'toolchain-input'}):
    raise SystemExit(0)
b=a.out/'build'
command=['meson','setup']+(['--reconfigure'] if (b/'build.ninja').exists() else [])
subprocess.run(command+[str(b),str(s),'-Dbonus='+a.bonus],check=True)
subprocess.run(['ninja','-C',str(b)],check=True)
shutil.copyfile(b/'probe.exe',a.out/'probe.exe')
(a.out/'probe.exe').chmod(0o755)
(a.out/'manifest.json').write_text(json.dumps({'files':{'probe.exe':hashlib.sha256((a.out/'probe.exe').read_bytes()).hexdigest()}}))
'''


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out',type=Path,required=True)
    a=p.parse_args()
    root=a.out.resolve();root.mkdir(parents=True,exist_ok=False)
    source=root/'source';source.mkdir()
    for name in ('src','include','subprojects'):(source/name).mkdir()
    (source/'tegra-x1-wddm/windows').mkdir(parents=True)
    (source/'tegra-x1-wddm/windows/external.h').write_text('#define EXTERNAL 0\n')
    (source/'worker.py').write_text('HELPER='+repr(str(HELPER))+'\n'+WORKER)
    (source/'meson.build').write_text("project('reuse-controls','c')\nexecutable('probe.exe',['src/main.c','src/other.c'],include_directories:include_directories('include'),c_args:['-DBONUS='+get_option('bonus')])\n")
    (source/'meson.options').write_text("option('bonus',type:'string',value:'0')\n")
    (source/'src/main.c').write_text('#include <stdio.h>\n#include "value.h"\n#include "../tegra-x1-wddm/windows/external.h"\nint other(void);\nint main(void) { printf("%d\\n", VALUE + BONUS + other() + EXTERNAL); return 0; }\n')
    (source/'src/other.c').write_text('int other(void) { return 0; }\n')
    (source/'include/value.h').write_text('#define VALUE 10\n')
    (source/'toolchain-input').write_text('dependency version 1\n')
    subprocess.run(['git','init','-q',source],check=True)
    subprocess.run(['git','-C',source,'add','.'],check=True)
    subprocess.run(['git','-C',source,'-c','user.name=Build Controls','-c','user.email=build-controls@localhost','commit','-qm','fixture'],check=True)
    work=root/'work'
    results=[]

    def run(label, value=None, hit=None, extra=(), fail=False):
        dest=root/label
        command=[sys.executable,str(source/'worker.py'),'--out',str(dest),'--work-dir',str(work),*extra]
        proc=subprocess.run(command,text=True,capture_output=True)
        (root/(label+'.stdout')).write_text(proc.stdout)
        (root/(label+'.stderr')).write_text(proc.stderr)
        if fail:
            assert proc.returncode != 0, label
            results.append({'case':label,'expected_failure':True,'exit':proc.returncode})
            return
        assert proc.returncode == 0,(label,proc.stdout,proc.stderr)
        r=json.loads((dest/'build-result.json').read_text())
        assert r['cache_hit']==hit,(label,r)
        # copyfile deliberately creates non-executable exports; execute the
        # actual Ninja target to test the compiler result, not wrapper metadata.
        observed=subprocess.check_output([work/'build/probe.exe'],text=True).strip()
        assert observed==str(value),(label,observed,value)
        results.append({'case':label,'value':int(observed),'hit':r['cache_hit'],
                        'seconds':r['elapsed_seconds'],'identity':r['identity'],
                        'invalidated_outputs':r.get('invalidated_outputs',[]),
                        'invalid_artifacts':r.get('invalid_artifacts',[])})
        (root/'results.json').write_text(json.dumps(results,indent=2)+'\n')
        return r

    first=run('first',10,False)
    run('repeat-new-evidence-directory',10,True)
    (source/'notes.md').write_text('Documentation only\n')
    subprocess.run(['git','-C',source,'-c','user.name=Build Controls','-c','user.email=build-controls@localhost','commit','--allow-empty','-qm','message only'],check=True)
    run('documentation-and-commit',10,True)
    main=source/'src/main.c';original=main.read_text();stat=main.stat()
    main.write_text(original.replace('VALUE + BONUS','VALUE + 1 + BONUS'))
    os.utime(main,ns=(stat.st_atime_ns,stat.st_mtime_ns))
    r=run('source-same-mtime',11,False)
    assert r['invalidated_outputs'],'content change must invalidate Ninja output'
    other=work/'build/probe.exe.p/src_other.c.o';other_time=other.stat().st_mtime_ns
    header=source/'include/value.h';stat=header.stat()
    header.write_text('#define VALUE 20\n')
    os.utime(header,ns=(stat.st_atime_ns,stat.st_mtime_ns))
    run('header-same-mtime',21,False)
    assert other.stat().st_mtime_ns==other_time,'unrelated object was recompiled'
    run('option',28,False,('--bonus','7'))
    (work/'build/probe.exe').unlink()
    run('missing-product',28,False,('--bonus','7'))
    binary=work/'build/probe.exe';stat=binary.stat();binary.write_bytes(b'corrupt')
    os.utime(binary,ns=(stat.st_atime_ns,stat.st_mtime_ns))
    run('corrupt-product',28,False,('--bonus','7'))
    good=main.read_text();main.write_text('this is deliberately invalid C\n')
    run('compiler-failure',extra=('--bonus','7'),fail=True)
    assert json.loads((work/'.reuse-state.json').read_text())['status']=='failed'
    main.write_text(good)
    run('after-failure',28,False,('--bonus','7'))
    run('after-recovery-repeat',28,True,('--bonus','7'))
    run('wrong-abi',extra=('--abi','different','--bonus','7'),fail=True)
    run('after-abi-rejection',28,True,('--bonus','7'))
    (source/'toolchain-input').write_text('dependency version 2\n')
    r=run('dependency-change',28,False,('--bonus','7'))
    assert r.get('incompatible_build_preserved')
    run('force-rebuild',28,False,('--bonus','7','--force-rebuild','explicit rebuild control'))
    source=source.rename(root/'renamed-source')
    run('source-directory-rename',28,True,('--bonus','7'))
    (source/'include/value.h').write_text('#define VALUE 22\n')
    run('edit-after-rename',30,False,('--bonus','7'))
    (source/'tegra-x1-wddm/windows/external.h').write_text('#define EXTERNAL 4\n')
    run('windows-abi-header-outside-src',34,False,('--bonus','7'))
    print(json.dumps({'status':'passed','cases':len(results),'results':str(root/'results.json')}))


if __name__=='__main__':
    main()

from pathlib import Path
import hashlib,json,shlex,subprocess,sys
q=Path(__file__).resolve().parent;a=sys.argv[1]
suffix='-'+sys.argv[2] if len(sys.argv)>2 else ''
b=q.parent/('a-depthblend/umd-'+a+'-initial/build')
ref=lambda p:{'path':str(p),'sha256':hashlib.sha256(p.read_bytes()).hexdigest()}
c=next(x for x in json.loads((b/'compile_commands.json').read_bytes())if x['file'].endswith('/tests/contracts.cpp'))
obj=q/('read-serial-'+a+suffix+'.obj');exe=q/('read-serial-'+a+suffix+'.exe')
compile_cmd=shlex.split(c['command'])
compile_cmd=[str(q/('read-serial-control'+suffix+'.cpp'))if x==c['file']else x.replace(c['output'],str(obj))for x in compile_cmd]
assert str(q/('read-serial-control'+suffix+'.cpp'))in compile_cmd and str(obj)in compile_cmd
last=subprocess.check_output(['ninja','-C',str(b),'-t','commands','src/nouveau/tgd3d/tests/tgd3d-contracts.exe'],text=True).splitlines()[-1]
link=shlex.split(last);old_exe=link[link.index('-o')+1];link[link.index('-o')+1]=str(exe)
link=[str(obj)if x==c['output']else x.replace(old_exe,str(exe))if x.startswith('-Wl,--out-implib=')else x for x in link]
original={x:ref(b/x)for x in link if x.endswith(('.obj','.a'))and x!=str(obj)and not x.startswith('-')}
with(q/('build-'+a+suffix+'.log')).open('xb')as log:
 subprocess.run(compile_cmd,cwd=b,stdout=log,stderr=log,check=True)
 subprocess.run(link,cwd=b,stdout=log,stderr=log,check=True)
for x,v in original.items():assert ref(b/x)==v
(q/('build-'+a+suffix+'.json')).write_text(json.dumps({'abi':a,'baseline_source':'8a1b363cb564f9e2da301d32644a1df4c60c02b1','source':ref(q/('read-serial-control'+suffix+'.cpp')),'binary':ref(exe),'compile':compile_cmd,'link':link,'reused_baseline_contract_objects':original,'production_sources_modified':False},indent=2)+'\n')
print(a,'control built',ref(exe),flush=True)

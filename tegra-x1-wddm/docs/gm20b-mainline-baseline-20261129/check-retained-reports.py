from pathlib import Path
import importlib.util,json
w=Path('/Users/rujian/Documents/Codex/switch-gm20b-baseline-promotion-20261129')
path=w/'tegra-x1-wddm/tools/check_graphics_baseline_push.py'
spec=importlib.util.spec_from_file_location('gate',path);m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
new='new';old='old';root='tegra-x1-wddm/docs/'
ledger={'faults':[],'baseline_comparisons':[{'before_commit':old,'previous_control_sha256':'c'*64,'legacy_predecessor_sha256':'a'*64,'legacy_predecessor_file':root+'legacy/qualification.json'}]}
data={(new,m.LEDGER):ledger,(new,m.BASELINE):{'qualification':root+'candidate/qualification.json','qualification_sha256':'b'*64},
      (new,root+'candidate/qualification.json'):{'cases':[{'evidence_file':'new-case.json'}],'baseline_cases':[{'evidence_file':'baseline-case.json'}],'system_log':{'restarts':[{'evidence_file':'new-boot.json'}]},'legacy_predecessor_sha256':'a'*64},
      (new,root+'candidate/previous-qualification.json'):{'cases':[{'evidence_file':'baseline-case.json'}],'provenance':{'baseline-raw.json':'d'*64}},
      (old,m.BASELINE):{'qualification':root+'registered/qualification.json'},
      (old,root+'registered/qualification.json'):{'cases':[{'evidence_file':'registered-case.json'}],'system_log':{'restarts':[{'evidence_file':'registered-boot.json'}]},'verified_fix':{'evidence':[{'evidence_file':'registered-fix.json'}]}},
      (new,root+'legacy/qualification.json'):{'cases':[{'evidence_file':'legacy-case.json','evidence_sha256':'c'*64}],'provenance':{'legacy-raw.json':'e'*64}}}
calls=[]
def blob(commit,path):
 calls.append((commit,path));return json.dumps(data[(commit,path)]).encode()
m.blob=blob
paths=m.retained_reports(new)
expected={root+p for p in ['candidate/qualification.json','candidate/new-case.json','candidate/baseline-case.json','candidate/new-boot.json',
'candidate/previous-qualification.json','candidate/baseline-raw.json','registered/qualification.json','registered/registered-case.json',
'registered/registered-boot.json','registered/registered-fix.json','legacy/qualification.json','legacy/legacy-case.json','legacy/legacy-raw.json']}
assert paths==expected,(paths^expected)
assert (old,root+'registered/qualification.json') in calls and (new,root+'legacy/qualification.json') in calls
# Normal historical comparisons still resolve the record in their old commit.
ledger['baseline_comparisons']=[{'before_commit':old,'previous_control_sha256':'c'*64}]
data[(old,root+'registered/qualification.json')]['cases'][0]['evidence_sha256']='c'*64
paths=m.retained_reports(new)
assert root+'registered/registered-case.json' in paths
print('PASS: new, reconstructed and formerly registered evidence remain protected; original history uses its original commit')

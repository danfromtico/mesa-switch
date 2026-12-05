# SPDX-License-Identifier: MIT
$ErrorActionPreference='Stop'
. (Join-Path $PSScriptRoot '../Baseline-Promotion.ps1')
$d=Join-Path $PSScriptRoot '../../../docs/owner-baseline-20261204'
$path=Join-Path $d 'qualification.json'
$e=Read-SwitchEvidence $path
$ledger=Read-SwitchPolicyJson (Join-Path $d 'selection-faults.json')
$previous=Read-SwitchPolicyJson (Join-Path $d 'previous-repository-baseline.json')
function Clone($x){$x|ConvertTo-Json -Depth 50|ConvertFrom-Json}
function MustBlock([scriptblock]$action){$blocked=$false;try{& $action}catch{$blocked=$true};if(!$blocked){throw 'Changed closeout selection passed'}}
Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path
Assert-SwitchChangedComponentLoads $previous.components $e.Data.components $e.Data
$device=Read-SwitchPolicyJson (Join-Path $d 'previous-device-baseline.json')
Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $device '' $path
$bad=Clone $e.Data;$bad.trial.gpu_code=43
MustBlock {Assert-SwitchPromotion $ledger $bad $e.Sha256 $bad.components $bad.directory $previous '' $path}
$bad=Clone $e.Data;$bad.acceptance.selection_scope='automatic'
MustBlock {Assert-SwitchPromotion $ledger $bad $e.Sha256 $bad.components $bad.directory $previous '' $path}
$bad=Clone $e.Data.components;$bad.'private-x86/TegraGpuD3DVk.dll'='f'*64
MustBlock {Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $bad $e.Data.directory $previous '' $path}
MustBlock {Assert-SwitchPromotion $ledger $e.Data ('f'*64) $e.Data.components $e.Data.directory $previous '' $path}
$changed=Clone $ledger;$new=Clone $ledger.faults[0];$new.id='TEST-NEW-CLOSEOUT-FAULT';$new.status='open';$new.resolution=$null;$changed.faults+=@($new)
MustBlock {Assert-SwitchPromotion $changed $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path}
$missing=Clone $ledger;$missing.faults=@($missing.faults|Select-Object -Skip 1)
MustBlock {Assert-SwitchPromotion $missing $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path}
'PASS exact owner closeout; changed qualification, code, components, scope and fault history rejected'

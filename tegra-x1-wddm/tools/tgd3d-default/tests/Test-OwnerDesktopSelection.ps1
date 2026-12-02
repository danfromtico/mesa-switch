# SPDX-License-Identifier: MIT
param([string]$PolicyDirectory=(Join-Path $PSScriptRoot '..'),
      [string]$DocsDirectory=(Join-Path $PSScriptRoot '../../../docs'))
$ErrorActionPreference='Stop'
. (Join-Path $PolicyDirectory 'Baseline-Promotion.ps1')
$folder=Join-Path $DocsDirectory 'mpo-disabled-20261201'
$path=Join-Path $folder 'qualification.json'
$e=Read-SwitchEvidence $path
$ledger=Read-SwitchPolicyJson (Join-Path $DocsDirectory 'open-faults.json')
$previous=Read-SwitchPolicyJson (Join-Path $folder 'previous-baseline.json')
function Clone($x){$x|ConvertTo-Json -Depth 50|ConvertFrom-Json}
function MustBlock([scriptblock]$action){
 $blocked=$false;try{& $action}catch{$blocked=$true}
 if(!$blocked){throw 'Changed owner selection unexpectedly passed'}
}
Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path
Assert-SwitchChangedComponentLoads $previous.components $e.Data.components $e.Data
$bad=Clone $e.Data;$bad.source_commit='f'*40
MustBlock {Assert-SwitchPromotion $ledger $bad $e.Sha256 $bad.components $bad.directory $previous '' $path}
$bad=Clone $e.Data;$bad.trial.gpu_code=43
MustBlock {Assert-SwitchPromotion $ledger $bad $e.Sha256 $bad.components $bad.directory $previous '' $path}
$bad=Clone $e.Data;$bad.components.'tegragpurender.sys'='f'*64
MustBlock {Assert-SwitchPromotion $ledger $bad $e.Sha256 $bad.components $bad.directory $previous '' $path}
MustBlock {Assert-SwitchPromotion $ledger $e.Data ('f'*64) $e.Data.components $e.Data.directory $previous '' $path}
$badLedger=Clone $ledger;$newFault=Clone $ledger.faults[0];$newFault.id='TEST-UNAPPROVED-NEW-FAULT';$newFault.status='open';$newFault.resolution=$null;$badLedger.faults+=@($newFault)
MustBlock {Assert-SwitchPromotion $badLedger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path}
Write-Output 'PASS pinned owner desktop selection; changed source, observation, components, document hash and new faults rejected'

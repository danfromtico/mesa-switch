# SPDX-License-Identifier: MIT
param([string]$PolicyDirectory=(Join-Path $PSScriptRoot '..'),
      [string]$DocsDirectory=(Join-Path $PSScriptRoot '../../../docs'))
$ErrorActionPreference='Stop'
. (Join-Path $PolicyDirectory 'Baseline-Promotion.ps1')
$folder=Join-Path $DocsDirectory 'mpo-disabled-20261201'
$path=Join-Path $folder 'qualification.json'
$e=Read-SwitchEvidence $path
$currentLedger=Read-SwitchPolicyJson (Join-Path $DocsDirectory 'open-faults.json')
# The positive control is the historical selection, bound to its original
# source ledger. Later candidate faults must still block reusing it today.
$historical=Join-Path $folder 'selection-faults.json'
if((Get-FileHash -LiteralPath $historical).Hash -ine '1261989dc6ea340e5005fc7865289d9964425b8531231102e867a43e0b821762'){throw 'Historical selection ledger changed'}
$ledger=Read-SwitchPolicyJson $historical
$previous=Read-SwitchPolicyJson (Join-Path $folder 'previous-baseline.json')
function Clone($x){$x|ConvertTo-Json -Depth 50|ConvertFrom-Json}
function MustBlock([scriptblock]$action){
 $blocked=$false;try{& $action}catch{$blocked=$true}
 if(!$blocked){throw 'Changed owner selection unexpectedly passed'}
}
Assert-SwitchPromotion $ledger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path
Assert-SwitchChangedComponentLoads $previous.components $e.Data.components $e.Data
$owner=Read-SwitchPolicyJson (Join-Path $folder 'owner-acceptance.json')
if(@($currentLedger.faults|Where-Object {$_.status -ceq 'open' -and $_.id -cnotin $owner.open_faults_retained}).Count){
 MustBlock {Assert-SwitchPromotion $currentLedger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path}
}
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

$folder=Join-Path $DocsDirectory 'q35-desktop-0x133-20261203'
$path=Join-Path $folder 'qualification.json'
$e=Read-SwitchEvidence $path
$previous=Read-SwitchPolicyJson (Join-Path $folder 'previous-baseline.json')
$original=Read-SwitchEvidence (Join-Path $folder 'selection-faults.json')
if ($original.Sha256 -cne '22746a5088aa9d4b36546a93abb0420093a0a9ba0abd43419a5c720fb13ca286') {throw 'Q35 selection ledger changed'}
Assert-SwitchPromotion $original.Data $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path
Assert-SwitchChangedComponentLoads $previous.components $e.Data.components $e.Data
$bad=Clone $e.Data
$bad.trial.one_time=$false
MustBlock {Assert-SwitchPromotion $original.Data $bad $e.Sha256 $bad.components $bad.directory $previous '' $path}
$bad=Clone $e.Data.components
$bad.'private-x86/TegraGpuD3DVk.dll'='f'*64
MustBlock {Assert-SwitchPromotion $original.Data $e.Data $e.Sha256 $bad $e.Data.directory $previous '' $path}
$badLedger=Clone $original.Data
$newFault=Clone $badLedger.faults[0]
$newFault.id='TEST-NEW-Q35-RESTART';$newFault.status='open';$newFault.resolution=$null;$badLedger.faults+=@($newFault)
MustBlock {Assert-SwitchPromotion $badLedger $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path}
$missing=Clone $original.Data
$missing.faults=@($missing.faults|Where-Object id -cne 'Q35-V3-PUBLIC-ARM64-DPC-WATCHDOG-153739')
MustBlock {Assert-SwitchPromotion $missing $e.Data $e.Sha256 $e.Data.components $e.Data.directory $previous '' $path}
MustBlock {Assert-SwitchPromotion $original.Data $e.Data 'bf103e058872af44299e7d7091dca958580fdabca4c40d3db154d02cf338c73c' $e.Data.components $e.Data.directory $previous '' $path}
Write-Output 'PASS Q35 one-use desktop selection, private x86 identity and retained open-fault gate'

# SPDX-License-Identifier: MIT
param([string]$PolicyDirectory=(Join-Path $PSScriptRoot '..'),
      [string]$DocsDirectory=(Join-Path $PSScriptRoot '../../../docs'))
$ErrorActionPreference='Stop'
. (Join-Path $PolicyDirectory 'Baseline-Promotion.ps1')
$folder=Join-Path $DocsDirectory 'nvk-portability-20261201'
# Original approval tests use the original fault snapshot; later approvals are tested separately.
$ledger=Read-SwitchPolicyJson (Join-Path $DocsDirectory 'mpo-disabled-20261201/previous-ledger.json')
$previous=Read-SwitchPolicyJson (Join-Path $folder 'previous-baseline.json')
$saved=Read-SwitchEvidence (Join-Path $folder 'qualification.json')
function Clone($Value){$Value|ConvertTo-Json -Depth 20|ConvertFrom-Json}
function Block([string]$Name,[scriptblock]$Test,[string]$Pattern){
    $message=$null
    try{& $Test}catch{$message=$_.Exception.Message}
    if(!$message -or $message -notmatch $Pattern){throw "Failed $Name, observed '$message'"}
    Write-Output "PASS $Name"
}
$scratch=Join-Path ([IO.Path]::GetTempPath()) ('switch-owner-'+[guid]::NewGuid().ToString('N'))
$null=[IO.Directory]::CreateDirectory($scratch)
try{
    $files=@('qualification.json','owner-acceptance.json')
    $files+=@($saved.Data.cases.evidence_file)+@($saved.Data.system_log.restarts.evidence_file)
    $files+=$saved.Data.trial.arm64x_implementation.evidence_file
    foreach($name in ($files|Sort-Object -Unique)){Copy-Item -LiteralPath (Join-Path $folder $name) -Destination (Join-Path $scratch $name)}
    $path=Join-Path $scratch 'qualification.json'
    $e=$saved.Data
    Assert-SwitchPromotion $ledger $e $saved.Sha256 $e.components $e.directory $previous '' $path
    Write-Output 'PASS original owner approval with exact hardware receipts'

    $bad=Clone $e;$bad.source_commit='f'*40
    Block 'approval cannot select another source' {Assert-SwitchPromotion $ledger $bad $saved.Sha256 $bad.components $bad.directory $previous '' $path} 'registered owner approval'
    Block 'approval cannot select another qualification' {Assert-SwitchPromotion $ledger $e ('f'*64) $e.components $e.directory $previous '' $path} 'registered owner approval'
    $bad=Clone $e;$bad.acceptance.evidence_file='../owner-acceptance.json'
    Block 'approval cannot redirect its receipt' {Assert-SwitchPromotion $ledger $bad $saved.Sha256 $bad.components $bad.directory $previous '' $path} 'registered owner approval'

    $receipt=Join-Path $scratch 'owner-acceptance.json'
    [IO.File]::AppendAllText($receipt,' ')
    Block 'modified approval bytes are rejected' {Assert-SwitchPromotion $ledger $e $saved.Sha256 $e.components $e.directory $previous '' $path} 'receipt bytes changed'
    Block 'ledger validation retains the approval receipt' {Assert-SwitchCaseFiles $e $path} 'mismatched hardware evidence'
    Copy-Item -LiteralPath (Join-Path $folder 'owner-acceptance.json') -Destination $receipt -Force
    Remove-Item -LiteralPath $receipt
    Block 'missing owner approval is rejected' {Assert-SwitchPromotion $ledger $e $saved.Sha256 $e.components $e.directory $previous '' $path} 'hardware qualification file'
    Copy-Item -LiteralPath (Join-Path $folder 'owner-acceptance.json') -Destination $receipt

    $hardware=Join-Path $scratch $e.cases[0].evidence_file
    [IO.File]::AppendAllText($hardware,' ')
    Block 'manual approval still requires exact hardware evidence' {Assert-SwitchPromotion $ledger $e $saved.Sha256 $e.components $e.directory $previous '' $path} 'mismatched hardware evidence'
    Copy-Item -LiteralPath (Join-Path $folder $e.cases[0].evidence_file) -Destination $hardware -Force

    $bad=Clone $e;$bad.trial.one_time=$false
    Block 'manual approval still requires one-time qualification' {Assert-SwitchPromotion $ledger $bad $saved.Sha256 $bad.components $bad.directory $previous '' $path} 'one-time'
    $bad=Clone $e;$bad.cases[0].output_verified=$false
    Block 'manual approval cannot hide a failed rendering case' {Assert-SwitchPromotion $ledger $bad $saved.Sha256 $bad.components $bad.directory $previous '' $path} 'hardware receipt|output_verified'
    $badLedger=Clone $ledger
    $newFault=Clone $ledger.faults[0];$newFault.id='TEST-NEW-UNAPPROVED-FAULT';$newFault.status='open';$newFault.resolution=$null
    $badLedger.faults+=@($newFault)
    Block 'original owner approval cannot waive a new open fault' {Assert-SwitchPromotion $badLedger $e $saved.Sha256 $e.components $e.directory $previous '' $path} 'does not cover new open fault'
    $badPrevious=Clone $previous;$badPrevious.source_commit='f'*40
    Block 'approval cannot replace another prior baseline' {Assert-SwitchPromotion $ledger $e $saved.Sha256 $e.components $e.directory $badPrevious '' $path} 'selected source or components'
    $bad=Clone $e;$bad.PSObject.Properties.Remove('acceptance')
    Block 'a qualification without approval uses the normal fault gate' {Assert-SwitchPromotion $ledger $bad $saved.Sha256 $bad.components $bad.directory $previous '' $path} 'Open faults block'
}finally{Remove-Item -LiteralPath $scratch -Recurse -Force}

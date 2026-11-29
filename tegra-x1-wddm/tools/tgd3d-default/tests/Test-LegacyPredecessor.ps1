# SPDX-License-Identifier: MIT
param([string]$PolicyDirectory=(Join-Path $PSScriptRoot '..'),
      [string]$DocsDirectory=(Join-Path $PSScriptRoot '../../../docs'))
$ErrorActionPreference='Stop'
. (Join-Path $PolicyDirectory 'Baseline-Promotion.ps1')
function Clone($v){$v|ConvertTo-Json -Depth 16|ConvertFrom-Json}
function Block([string]$name,[scriptblock]$test,[string]$pattern){
    $caught=$null;try{& $test}catch{$caught=$_.Exception.Message}
    if(!$caught -or $caught -notmatch $pattern){throw "Failed $name : $caught"}
    Write-Output "PASS $name"
}
$path=Join-Path $DocsDirectory 'gm20b-mainline-baseline-20261129/legacy-b0/qualification.json'
$known='7ae14146116579392eb5dbfd07a5a404f629403c7719fb9b12063f5c98f40487'
$reference=Read-SwitchPolicyJson $path
$actual=$reference.device_previous
$registered=$reference.registered_previous
foreach($prior in @($actual,$registered)){
    $resolved=Resolve-SwitchLegacyPredecessor $prior $known $path
    if($resolved.source_commit -cne $actual.source_commit -or !(Test-SwitchSameProfile $resolved.components $actual.components) -or $resolved.qualification_sha256 -cne $known){throw 'Wrong resolved predecessor'}
}
$again=Resolve-SwitchLegacyPredecessor $resolved $known $path
if($again.qualification_sha256 -cne $known){throw 'Non-idempotent reference resolution'}
if(![object]::ReferenceEquals($actual,(Resolve-SwitchLegacyPredecessor $actual '' ''))){throw 'Normal predecessor flow changed'}
Write-Output 'PASS exact registered and device legacy identities; idempotence and unchanged normal path'
Block 'unrecognized reference' {Resolve-SwitchLegacyPredecessor $actual ('f'*64) $path} 'Unknown legacy'
foreach($field in @('source_commit','directory','qualification','qualification_sha256')){
    $bad=Clone $actual;$bad.$field='unrecognized'
    Block "different predecessor $field" {Resolve-SwitchLegacyPredecessor $bad $known $path} 'exact recorded predecessor'
}
$bad=Clone $actual;$bad.components.'tegragpurender.sys'='f'*64
Block 'different predecessor KMD' {Resolve-SwitchLegacyPredecessor $bad $known $path} 'exact recorded predecessor'
$bad=Clone $actual;$bad.components|Add-Member NoteProperty 'unexpected.dll' ('e'*64)
Block 'additional unaccepted component' {Resolve-SwitchLegacyPredecessor $bad $known $path} 'exact recorded predecessor'
$temp=Join-Path ([IO.Path]::GetTempPath()) ('legacy-predecessor-'+[guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($temp)
try{
    Copy-Item (Join-Path (Split-Path $path) '*') $temp
    $copy=Join-Path $temp 'qualification.json'
    [IO.File]::AppendAllText($copy,' ')
    Block 'modified reconstruction' {Resolve-SwitchLegacyPredecessor $actual $known $copy} 'reference changed'
    Copy-Item $path $copy -Force
    $raw=Join-Path $temp 'original-reference-raw.json'
    [IO.File]::AppendAllText($raw,' ')
    Block 'modified raw hardware provenance' {Resolve-SwitchLegacyPredecessor $actual $known $copy} 'provenance changed'
    Copy-Item (Join-Path (Split-Path $path) 'original-reference-raw.json') $raw -Force
    $case=Join-Path $temp 'baseline-arm64.json';[IO.File]::AppendAllText($case,' ')
    Block 'modified baseline case' {Resolve-SwitchLegacyPredecessor $actual $known $copy} 'hardware case changed'
}finally{Remove-Item -LiteralPath $temp -Recurse -Force}
# CPU-only negative fixtures: recognizing B0 must not approve a new candidate.
$ledger=Read-SwitchPolicyJson (Join-Path $DocsDirectory 'open-faults.json')
$candidate=Clone $actual.components;$candidate.'tg_d3d_arm64.dll'='a'*64
$case=[pscustomobject]@{name='CPU fixture only';passed=$true;before_boot=110;after_boot=110;evidence_sha256='c'*64;evidence_file='case.json';output_verified=$true;normal_exit=$true;desktop_available=$true}
$boot=[pscustomobject]@{kind='controlled';explained=$true;cause='CPU fixture only';boot_record=110;system_records=@(102,110);evidence_sha256='d'*64;evidence_file='boot.json'}
$e=[pscustomobject]@{schema=1;change_kind='presentation';source_commit='1'*40;base_commit=$actual.source_commit;changed_paths=@('src/nouveau/tgd3d/tgd3d_draw.cpp');directory='candidate-contract';components=$candidate;
    legacy_predecessor_sha256=$known;trial=[pscustomobject]@{one_time=$true;power='Online';gpu_code=0;boot_record=110;loaded=$candidate};
    system_log=[pscustomobject]@{complete=$true;first_record=100;last_record=190;boot_records=@(110);abnormal_events=@();restarts=@($boot)};cases=@($case)}
Block 'open faults still block a new presentation candidate' {Assert-SwitchPromotion $ledger $e ('b'*64) $candidate $e.directory $actual $path} 'Open faults block'
$e.trial.one_time=$false
Block 'one-time candidate evidence still mandatory' {Assert-SwitchPromotion $ledger $e ('b'*64) $candidate $e.directory $actual $path} 'one-time AC boot'
$e.trial.one_time=$true;$e.system_log.restarts[0].explained=$false
Block 'unexplained reboot still blocks candidate' {Assert-SwitchPromotion $ledger $e ('b'*64) $candidate $e.directory $actual $path} 'unexplained or unbounded restart'
Write-Output 'LEGACY_PREDECESSOR_TESTS_PASS'

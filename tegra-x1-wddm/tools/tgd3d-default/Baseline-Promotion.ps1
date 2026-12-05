# SPDX-License-Identifier: MIT
# Shared gate for baseline selection, publication and on-device permanent permission.

function Read-SwitchPolicyJson([string]$Path) {
    if (![IO.File]::Exists($Path)) { throw "Required policy or evidence file is missing: $Path" }
    $document = [IO.File]::ReadAllText($Path) | ConvertFrom-Json -ErrorAction Stop
    if ($null -eq $document -or $document -isnot [pscustomobject]) { throw "Expected a JSON object: $Path" }
    return $document
}

function Assert-SwitchHash([string]$Value) {
    if ($Value -notmatch '^[0-9a-f]{64}$') { throw 'Invalid SHA-256 in policy or evidence' }
}

function Test-SwitchRecordId($Value) {
    return (($Value -is [int] -or $Value -is [long]) -and $Value -gt 0)
}

function Assert-SwitchProfile($Profile) {
    if ($Profile -isnot [pscustomobject]) { throw 'Missing component profile' }
    $names = @($Profile.PSObject.Properties.Name)
    foreach ($name in @('tegragpurender.sys','TegraGpuD3DVk.dll','libvulkan_nouveau.dll','tg_d3d_arm64.dll','tg_d3d_x64.dll','tg_nvk_arm64.dll','tg_nvk_x64.dll')) {
        if ($name -notin $names) { throw "Required graphics component missing: $name" }
    }
    $privateX86=@('private-x86/TegraGpuD3DVk.dll','private-x86/libvulkan_nouveau.dll')
    $privateCount=@($names|Where-Object {$_ -cin $privateX86}).Count
    if ($privateCount -ne 0 -and $privateCount -ne 2) { throw 'The private x86 UMD and ICD must be tracked together' }
    foreach ($entry in $Profile.PSObject.Properties) {
        if ($entry.Name -cne 'nv_acr_ucode_prod.bin' -and $entry.Name -cnotin $privateX86 -and $entry.Name -notmatch '^[a-z0-9_-]+\.(sys|dll)$') { throw "Unexpected graphics component name: $($entry.Name)" }
        Assert-SwitchHash $entry.Value
    }
}

function Test-SwitchSameProfile($First, $Second) {
    Assert-SwitchProfile $First
    Assert-SwitchProfile $Second
    if (@($First.PSObject.Properties).Count -ne @($Second.PSObject.Properties).Count) { return $false }
    foreach ($entry in $First.PSObject.Properties) {
        $other = $Second.PSObject.Properties[$entry.Name]
        if (!$other -or $other.Value -ne $entry.Value) { return $false }
    }
    return $true
}

function Get-SwitchDesktopComponents($Trial) {
    @('tegragpurender.sys','TegraGpuD3DVk.dll','libvulkan_nouveau.dll','tg_nvk_arm64.dll')
    if (!$Trial.arm64x_implementation) { 'tg_d3d_arm64.dll' }
}

function Assert-SwitchArm64xImplementation($Evidence,$Candidate,[string]$Directory) {
    $proof=$Evidence.trial.arm64x_implementation
    $component='TegraGpuD3DVk.dll'
    $hash=$Candidate.PSObject.Properties[$component].Value
    if ($proof -isnot [pscustomobject] -or $proof.sha256 -ne $hash -or
        $proof.native_machine -cnotin @('0xaa64','0xa64e') -or
        $proof.ec_machine -cnotin @('0x8664','0xa641') -or
        $proof.native_exports -isnot [pscustomobject] -or $proof.ec_exports -isnot [pscustomobject]) {
        throw 'The full ARM64X UMD needs a matching two-view PE inspection'
    }
    Assert-SwitchHash $proof.evidence_sha256
    foreach($export in @('OpenAdapter','OpenAdapter10','OpenAdapter10_2')) {
        $native=$proof.native_exports.PSObject.Properties[$export].Value
        $ec=$proof.ec_exports.PSObject.Properties[$export].Value
        if (!(Test-SwitchRecordId $native) -or !(Test-SwitchRecordId $ec) -or $native -eq $ec) {
            throw "Both ARM64X views need a distinct implementation of $export"
        }
    }
    $path=$Directory.TrimEnd([char]92,[char]47)+'\app\'+$component
    $caseHashes=@()
    $clientHashes=@()
    foreach($abi in @('arm64','x64','arm64ec')) {
        $matches=@($Evidence.cases|Where-Object {
            $_.client_abi -ceq $abi -and $_.before_boot -eq $Evidence.trial.boot_record -and
            $_.loaded_components.PSObject.Properties[$component].Value -eq $hash -and
            $_.loaded_component_paths.PSObject.Properties[$component].Value -ieq $path -and
            $_.hardware_draw -is [bool] -and $_.hardware_draw -and
            $_.output_verified -is [bool] -and $_.output_verified -and
            $_.normal_exit -is [bool] -and $_.normal_exit -and
            $_.desktop_available -is [bool] -and $_.desktop_available
        })
        if (!$matches.Count) { throw "The full ARM64X UMD needs a loaded hardware receipt for $abi" }
        Assert-SwitchPassingCase $matches[0]
        Assert-SwitchHash $matches[0].client_sha256
        $caseHashes+=$matches[0].evidence_sha256
        $clientHashes+=$matches[0].client_sha256
    }
    if (@($caseHashes|Sort-Object -Unique).Count -ne 3 -or @($clientHashes|Sort-Object -Unique).Count -ne 3) {
        throw 'Each ARM64X client ABI needs its own executable and hardware receipt'
    }
}

# Owner decisions bind the source, scope, qualification and original receipts.
function Test-SwitchOwnerDesktopSelection($Evidence) {
    if ($Evidence.source_commit -ceq '4f6d7dfa2a0bd4e395f7c3aede844e596adfa71f') {
        return ($Evidence.acceptance.mode -ceq 'owner-manual' -and $Evidence.acceptance.selection_scope -ceq 'owner-confirmed-closeout' -and
            $Evidence.acceptance.evidence_sha256 -ceq 'b175da90309ebd9b6cd40a824add0d5b7a4c4e4d05d41f5de47d7a25a8c95c64')
    }

    if ($Evidence.source_commit -ceq 'eda2a8c75f6e148985ea0be39004f415ca725095') {
        return ($Evidence.acceptance.mode -ceq 'owner-manual' -and
            $Evidence.acceptance.selection_scope -ceq 'owner-authorized-one-time-desktop' -and
            $Evidence.acceptance.evidence_sha256 -ceq '13d1969a8c4f16cb11a9e0eca9606db52e2d6f305b7fb99b97986120ef0dc288')
    }
    return ($Evidence.source_commit -ceq '5d45f201a2f440faf9414209b0b20f5091855f7a' -and
        $Evidence.acceptance.mode -ceq 'owner-manual' -and
        $Evidence.acceptance.selection_scope -ceq 'owner-confirmed-desktop-permanent' -and
        $Evidence.acceptance.evidence_sha256 -ceq '4ff156c3f9f10039dc71f986eba24e980a96c7c64f01bb7cb55eaf594f0eabd6')
}

# This exact owner decision waives the remaining workload suites, not identity,
# Code 0, ACL, controlled-boot or retained-fault checks.
function Assert-SwitchOwnerCloseoutSelection($Ledger,$Evidence,[string]$Hash,$Candidate,[string]$Directory,$Previous,[string]$Qualification) {
    if ($Hash -cne 'ee411091ea1c35088a33334a0056f2e06fab6636767db13e4404afae075be1a7' -or !(Test-SwitchOwnerDesktopSelection $Evidence)) { throw 'Unregistered closeout selection' }
    $saved=Read-SwitchEvidence $Qualification
    if ($saved.Sha256 -cne $Hash -or ($saved.Data|ConvertTo-Json -Depth 50 -Compress) -cne ($Evidence|ConvertTo-Json -Depth 50 -Compress)) { throw 'Closeout qualification changed' }
    Assert-SwitchFaultLedger $Ledger
    Assert-SwitchCaseFiles $Evidence $Qualification
    $folder=Split-Path $Qualification
    $owner=Read-SwitchEvidence (Join-Path $folder 'owner-acceptance.json')
    if ($owner.Sha256 -cne 'b175da90309ebd9b6cd40a824add0d5b7a4c4e4d05d41f5de47d7a25a8c95c64' -or
        $owner.Data.source_commit -cne $Evidence.source_commit -or $Directory -cne $owner.Data.directory -or
        !(Test-SwitchSameProfile $Candidate $owner.Data.components) -or !(Test-SwitchSameProfile $Candidate $Evidence.components)) { throw 'Closeout owner or component identity differs' }
    $atSelection=Read-SwitchEvidence (Join-Path $folder 'selection-faults.json')
    if ($atSelection.Sha256 -cne '3399ddac101a2d0466f78f98ab7819f0c435d00cf0c004939947246e43cfe211') { throw 'Closeout fault snapshot changed' }
    Assert-SwitchFaultHistory $atSelection.Data $Ledger
    foreach ($fault in @($Ledger.faults|Where-Object status -ceq 'open')) {
        if ($fault.id -cnotin $owner.Data.open_faults_retained) { throw 'Closeout selection omits an open fault' }
    }
    $predecessors=@(foreach($kind in 'repository','device') {
        $r=Read-SwitchEvidence (Join-Path $folder ('previous-'+$kind+'-baseline.json'))
        if($r.Sha256 -cne $Evidence.('predecessor_'+$kind+'_sha256')){throw 'Closeout predecessor receipt changed'}
        $r.Data
    })
    if(!$Previous -or @($predecessors|Where-Object {$_.source_commit -ceq $Previous.source_commit -and $_.directory -ceq $Previous.directory -and (Test-SwitchSameProfile $_.components $Previous.components)}).Count -eq 0){throw 'Unexpected closeout predecessor'}
    $a=Read-SwitchPolicyJson (Join-Path $folder 'activation.json')
    $s=$a.snapshot;$b=$s.boot.id
    $devices=@($s.units|ForEach-Object {$_.devices})
    $kernel=@($s.units|Where-Object name -ceq 'tegragpurender')
    if ($b -ne $Evidence.trial.boot_record -or !$Evidence.trial.one_time -or $Evidence.trial.gpu_code -ne 0 -or
        $s.gpu_permanent -ne $false -or $s.gpu_once -ne $true -or $a.token_word -ne 0 -or $a.token_bytes -ne 4096 -or
        $devices.Count -ne 11 -or @($devices|Where-Object code -ne 0).Count -or $kernel.Count -ne 1 -or
        $kernel[0].module.sha256 -cne $Candidate.'tegragpurender.sys') { throw 'Closeout live identity differs' }
    foreach ($process in 'dwm','explorer') {
        if (@($s.desktop|Where-Object {$_.name -ceq $process -and $_.responding}).Count -ne 1) { throw 'Closeout desktop unavailable' }
        foreach ($name in 'TegraGpuD3DVk.dll','libvulkan_nouveau.dll','tg_nvk_arm64.dll') {
            if (@($a.modules|Where-Object {$_.process -ceq $process -and $_.path -ieq ($Directory+'\app\'+$name) -and $_.sha256 -ceq $Candidate.$name}).Count -ne 1) { throw 'Closeout loaded module differs' }
        }
    }
    if ($a.acl.passed -ne $true -or $a.acl.files -ne 26 -or $a.acl.directories -ne 4 -or
        @($a.acl.objects).Count -ne 30 -or @($a.acl.objects|Where-Object passed -ne $true).Count) { throw 'Closeout explicit ACL receipt differs' }
    if ($a.bookmark.first_record -ne $Evidence.system_log.first_record -or $a.system_last -ne $Evidence.system_log.last_record -or
        @($a.faults).Count -or @($Evidence.system_log.abnormal_events).Count -or @($Evidence.system_log.boot_records).Count -ne 1 -or
        $Evidence.system_log.boot_records[0] -ne $b) { throw 'Closeout restart interval differs' }
    $boots=@($a.events|Where-Object {$_.id -eq 12 -and $_.provider -eq 'Microsoft-Windows-Kernel-General'})
    $intents=@($a.events|Where-Object {$_.id -eq 1074 -and $_.provider -eq 'User32' -and $_.rid -lt $b})
    if ($boots.Count -ne 1 -or $boots[0].rid -ne $b -or !$intents.Count) { throw 'Closeout boot lacks Windows intent' }
    $full=$Candidate.'TegraGpuD3DVk.dll'
    if ($full -cne $Candidate.'tg_d3d_arm64.dll' -or $full -cne $Candidate.'tg_d3d_x64.dll' -or
        $full -cne $Evidence.trial.arm64x_implementation.sha256) { throw 'Closeout ARM64X identity differs' }
}

function Assert-SwitchOwnerDesktopSelection($Ledger,$Evidence,[string]$Hash,$Candidate,[string]$Directory,$Previous,[string]$Qualification) {
    if ($Evidence.source_commit -ceq '4f6d7dfa2a0bd4e395f7c3aede844e596adfa71f') {
        Assert-SwitchOwnerCloseoutSelection $Ledger $Evidence $Hash $Candidate $Directory $Previous $Qualification
        return
    }

    $oneTime=$Evidence.acceptance.selection_scope -ceq 'owner-authorized-one-time-desktop'
    $expectedHash=if($oneTime){'9423e4f998cf3b3c6e0fbff87fcd61e348ce29199c5242455afdb18797b3fda6'}else{'bf103e058872af44299e7d7091dca958580fdabca4c40d3db154d02cf338c73c'}
    if ($Hash -cne $expectedHash -or !(Test-SwitchOwnerDesktopSelection $Evidence)) { throw 'No registered owner desktop selection' }
    $saved=Read-SwitchEvidence $Qualification
    if ($saved.Sha256 -cne $Hash -or ($saved.Data|ConvertTo-Json -Depth 50 -Compress) -cne ($Evidence|ConvertTo-Json -Depth 50 -Compress)) { throw 'Owner-selected qualification bytes changed' }
    Assert-SwitchFaultLedger $Ledger
    Assert-SwitchCaseFiles $Evidence $Qualification
    $ownerFile=Join-Path (Split-Path $Qualification) 'owner-acceptance.json'
    $owner=Read-SwitchEvidence $ownerFile
    if ($owner.Sha256 -cne $Evidence.acceptance.evidence_sha256 -or
        $owner.Data.decision -cne 'accept-baseline-and-publish' -or
        $owner.Data.source_commit -cne $Evidence.source_commit -or
        $owner.Data.previous_source_commit -cne $Evidence.base_commit -or
        !$Previous -or $Previous.source_commit -cne $Evidence.base_commit -or
        $Directory -cne $Evidence.directory -or $owner.Data.directory -cne $Directory -or
        !(Test-SwitchSameProfile $Candidate $Evidence.components) -or
        !(Test-SwitchSameProfile $owner.Data.components $Candidate)) { throw 'Owner selection source or component identity differs' }
    foreach ($fault in @($Ledger.faults|Where-Object status -ceq 'open')) {
        if ($fault.id -cnotin $owner.Data.open_faults_retained) { throw 'Owner selection does not cover new open fault' }
    }
    if ($oneTime) {
        $root=Split-Path $Qualification
        $atSelection=Read-SwitchEvidence (Join-Path $root 'selection-faults.json')
        if ($atSelection.Sha256 -cne '22746a5088aa9d4b36546a93abb0420093a0a9ba0abd43419a5c720fb13ca286') { throw 'Q35 selection ledger changed' }
        Assert-SwitchFaultHistory $atSelection.Data $Ledger
        foreach ($name in 'desktop','clients','package','previous','previous_qualification') {
            $ref=$owner.Data.$name
            if ((Get-FileHash -LiteralPath (Join-Path $root $ref.evidence_file) -ErrorAction Stop).Hash -ine $ref.evidence_sha256) { throw "Q35 desktop evidence changed: $name" }
        }
        $interval=Read-SwitchPolicyJson (Join-Path $root $owner.Data.desktop.evidence_file)
        $live=$interval.state
        $kernel=$live.kernel.loaded_file_sha256
        if ($live.token -ne 0 -or !$live.kernel.started -or $live.kernel.boot -ne $live.boot -or
            !(Test-SwitchSameProfile $live.components $Candidate) -or
            $interval.bookmark.first_record -ne $Evidence.system_log.first_record -or $interval.interval_last -ne $Evidence.system_log.last_record -or
            @($interval.events|Where-Object {$_.id -in 41,1001,4101,6008}).Count) { throw 'Q35 one-time kernel or restart evidence differs' }
        $clients=Read-SwitchPolicyJson (Join-Path $root $owner.Data.clients.evidence_file)
        if (!$clients.passed -or $clients.boot -ne $live.boot) { throw 'Q35 module observation is outside the trial boot' }
        foreach ($abi in 'x86','x64','arm64ec') {
            $client=@($clients.clients|Where-Object abi -ceq $abi)
            if ($client.Count -ne 1 -or $client[0].os_exit -ne 0) { throw "Missing Q35 client exit: $abi" }
            $names=if($abi -eq 'x86'){@('private-x86/TegraGpuD3DVk.dll','private-x86/libvulkan_nouveau.dll')}else{@('TegraGpuD3DVk.dll','libvulkan_nouveau.dll','tg_nvk_x64.dll')}
            foreach ($name in $names) {
                $relative=if($abi -eq 'x86'){$name.Replace('/','\')}else{'app\'+$name}
                $path=$Directory+'\'+$relative
                if (@($client[0].modules|Where-Object {$_.path -ieq $path -and $_.sha256 -ceq $Candidate.$name}).Count -ne 1) { throw "Q35 client module differs: $abi $name" }
            }
        }
        $full=$Candidate.'TegraGpuD3DVk.dll'
        if ($full -cne $Candidate.'tg_d3d_arm64.dll' -or $full -cne $Candidate.'tg_d3d_x64.dll' -or $full -cne $Evidence.trial.arm64x_implementation.sha256) { throw 'Q35 ARM64X slot identity differs' }
    } else {
        $live=Read-SwitchPolicyJson (Join-Path (Split-Path $Qualification) 'post-restart-live.json')
        $kernel=$live.kmd_disk_hash
    }
    if ($live.code -ne 0 -or $live.permanent -isnot [bool] -or $live.one_time -isnot [bool] -or
        $live.permanent -eq $oneTime -or $live.one_time -ne $oneTime -or
        $live.boot -ne $Evidence.trial.boot_record -or
        $live.directory -cne $Directory -or $kernel -cne $Candidate.'tegragpurender.sys') { throw 'Owner selection lacks matching desktop readback' }
    foreach ($process in @('dwm','explorer')) {
        if ($oneTime -and @($live.desktop|Where-Object {$_.Name -ieq $process -and $_.Responding}).Count -ne 1) { throw "Q35 desktop unavailable: $process" }
        foreach ($name in @('TegraGpuD3DVk.dll','libvulkan_nouveau.dll','tg_nvk_arm64.dll')) {
            $matches=@($live.modules|Where-Object {$_.process -ceq $process -and
                $_.path -ieq ($Directory+'\app\'+$name) -and $_.sha256 -ceq $Candidate.$name})
            if ($matches.Count -ne 1) { throw 'Owner selection loaded user-mode identity differs' }
        }
    }
}

function Assert-SwitchChangedComponentLoads($Accepted,$Candidate,$Evidence) {
    if (Test-SwitchOwnerDesktopSelection $Evidence) {
        if (!(Test-SwitchSameProfile $Candidate $Evidence.components)) { throw 'Owner selection components changed' }
        return # Exact selection was checked by Assert-SwitchOwnerDesktopSelection.
    }
    if ($Accepted -and $Accepted.PSObject.Properties['nv_acr_ucode_prod.bin'] -and !$Candidate.PSObject.Properties['nv_acr_ucode_prod.bin']) {
        throw 'The candidate must identify the already tracked ACR firmware'
    }
    foreach ($name in @('private-x86/TegraGpuD3DVk.dll','private-x86/libvulkan_nouveau.dll')) {
        if ($Accepted -and $Accepted.PSObject.Properties[$name] -and !$Candidate.PSObject.Properties[$name]) {
            throw 'The candidate must retain the tracked private x86 implementation'
        }
    }
    $desktopNames=@(Get-SwitchDesktopComponents $Evidence.trial)
    foreach ($entry in $Candidate.PSObject.Properties) {
        if ($entry.Name -in $desktopNames) { continue }
        $prior=if($Accepted){$Accepted.PSObject.Properties[$entry.Name]}
        if ($prior -and $prior.Value -eq $entry.Value) { continue }
        # Full ARM64X packages retain these compatibility filenames as exact
        # copies of the tested implementation. They are not separate leaves.
        # Validate both views and all three clients before accepting identity.
        if ($entry.Name -cin @('tg_d3d_arm64.dll','tg_d3d_x64.dll') -and
            $Evidence.trial.arm64x_implementation -and
            $entry.Value -eq $Candidate.'TegraGpuD3DVk.dll') {
            Assert-SwitchArm64xImplementation $Evidence $Candidate $Evidence.directory
            continue
        }
        $measured=@($Evidence.cases|Where-Object {
            $_.before_boot -eq $Evidence.trial.boot_record -and $_.loaded_components -and
            $_.loaded_components.PSObject.Properties[$entry.Name].Value -eq $entry.Value -and
            (!$entry.Name.StartsWith('private-x86/') -or
                ($_.client_abi -ceq 'x86' -and $_.passed -eq $true -and $_.output_verified -eq $true -and
                 $_.normal_exit -eq $true -and $_.after_boot -eq $_.before_boot))
        })
        if (!$measured.Count) { throw "No test on the candidate boot loaded the changed component: $($entry.Name)" }
    }
}

function Assert-SwitchPassingCase($Case) {
    if ([string]::IsNullOrWhiteSpace($Case.name) -or $Case.passed -isnot [bool] -or !$Case.passed) { throw 'A passing named hardware case is required' }
    if (!(Test-SwitchRecordId $Case.before_boot) -or !(Test-SwitchRecordId $Case.after_boot) -or $Case.after_boot -ne $Case.before_boot) { throw 'A hardware case crossed a boot or lacks boot evidence' }
    Assert-SwitchHash $Case.evidence_sha256
}

function Assert-SwitchScopedFix($Fix) {
    if (!$Fix -or $Fix.scope -isnot [string] -or [string]::IsNullOrWhiteSpace($Fix.scope) -or
        [string]::IsNullOrWhiteSpace($Fix.root_cause) -or $Fix.commit -notmatch '^[0-9a-f]{40}$' -or
        $Fix.root_cause_confirmed -isnot [bool] -or !$Fix.root_cause_confirmed -or
        $Fix.independent_review_passed -isnot [bool] -or !$Fix.independent_review_passed -or
        $Fix.build_signed -isnot [bool] -or !$Fix.build_signed -or $Fix.output_required -isnot [bool]) {
        throw 'Scoped repair lacks a confirmed cause, independent review, signed build or output scope'
    }
    Assert-SwitchProfile $Fix.components
    if ([string]::IsNullOrWhiteSpace($Fix.component) -or !$Fix.components.PSObject.Properties[$Fix.component]) {
        throw 'Scoped repair must identify its component'
    }
    $proofFiles = [ordered]@{causal_evidence_sha256='causal_evidence_file';code_review_sha256='code_review_file';build_sha256='build_file'}
    $hashes = @()
    foreach ($entry in $proofFiles.GetEnumerator()) {
        Assert-SwitchHash $Fix.($entry.Key)
        $hashes += $Fix.($entry.Key)
        $file = $Fix.($entry.Value)
        if ($file -isnot [string] -or $file -notmatch '^tegra-x1-wddm/docs/[a-z0-9_./-]+$' -or $file.Split('/') -contains '..') {
            throw 'Scoped repair needs repository-relative supporting evidence files'
        }
    }
    if (@($hashes | Sort-Object -Unique).Count -ne 3) { throw 'Scoped repair evidence files must be distinct' }
}

function Assert-SwitchFaultLedger($Ledger) {
    if ($Ledger.schema -ne 1 -or $Ledger.faults -isnot [array] -or $Ledger.independent_qualifications -isnot [array]) { throw 'Invalid open-fault ledger schema' }
    $ids = @{}
    foreach ($fault in $Ledger.faults) {
        if ($fault.id -notmatch '^[A-Z0-9][A-Z0-9-]+$' -or $ids.ContainsKey($fault.id)) { throw 'Missing or duplicate fault identifier' }
        $ids[$fault.id] = $true
        if ($fault.status -cnotin @('open','closed') -or $fault.affected_scopes -isnot [array] -or !$fault.affected_scopes.Count -or $fault.evidence -isnot [array] -or !$fault.evidence.Count) { throw "Incomplete fault: $($fault.id)" }
        foreach ($field in @('kind','trigger','cause','daily_workaround','close_when')) {
            if ([string]::IsNullOrWhiteSpace($fault.$field)) { throw "Fault $($fault.id) lacks $field" }
        }
        foreach ($v in @($fault.affected_scopes)) {
            if ($v -isnot [string] -or [string]::IsNullOrWhiteSpace($v)) { throw "Empty fault reference or scope: $($fault.id)" }
        }
        foreach ($reference in $fault.evidence) {
            if ($reference -is [string]) {
                if ([string]::IsNullOrWhiteSpace($reference)) { throw "Empty fault reference or scope: $($fault.id)" }
            } elseif ($reference -is [pscustomobject] -and $reference.file -is [string] -and
                      $reference.file -match '^tegra-x1-wddm/docs/[a-z0-9_./-]+$' -and
                      $reference.file.Split('/') -notcontains '..') {
                # Early DC receipts used a path plus a full content hash. Keep
                # that stronger binding when validating the retained history.
                Assert-SwitchHash $reference.sha256
            } else { throw "Invalid structured fault reference: $($fault.id)" }
        }
        if ($fault.PSObject.Properties['verified_fix']) { Assert-SwitchScopedFix $fault.verified_fix }
        if ($fault.status -ceq 'open') {
            if ($null -ne $fault.resolution) { throw "Open fault has a closure record: $($fault.id)" }
            continue
        }
        $fix = $fault.resolution
        if (!$fix -or [string]::IsNullOrWhiteSpace($fix.root_cause) -or $fix.root_cause_confirmed -isnot [bool] -or !$fix.root_cause_confirmed -or $fix.commit -notmatch '^[0-9a-f]{40}$' -or $fix.original_scenario_runs -isnot [array] -or $fix.original_scenario_runs.Count -lt 3) { throw "Closure evidence is incomplete: $($fault.id)" }
        Assert-SwitchHash $fix.causal_evidence_sha256
        if('presentation' -in $fault.affected_scopes -or 'wddm' -in $fault.affected_scopes){
            Assert-SwitchProfile $fix.components
        }else{
            if($fix.components -isnot [pscustomobject] -or !@($fix.components.PSObject.Properties.Name).Count){throw 'Missing repaired component identities'}
            foreach($entry in $fix.components.PSObject.Properties){Assert-SwitchHash $entry.Value}
        }
        foreach ($test in $fix.original_scenario_runs) {
            Assert-SwitchPassingCase $test
            foreach ($field in @('original_trigger','output_verified','normal_exit','desktop_available')) {
                if ($test.$field -isnot [bool] -or !$test.$field) { throw "Closure run lacks $field for $($fault.id)" }
            }
        }
        if (@($fix.original_scenario_runs.evidence_sha256 | Sort-Object -Unique).Count -ne $fix.original_scenario_runs.Count) { throw "Duplicate closure evidence: $($fault.id)" }
    }
    $approvals = @{}
    foreach ($approval in $Ledger.independent_qualifications) {
        Assert-SwitchHash $approval.evidence_sha256
        if ($approvals.ContainsKey($approval.evidence_sha256) -or $approval.independence -isnot [array] -or !$approval.independence.Count) { throw 'Invalid independent qualification' }
        $approvals[$approval.evidence_sha256] = $true
        $seen = @{}
        foreach ($item in $approval.independence) {
            if (!$ids.ContainsKey([string]$item.fault_id) -or $seen.ContainsKey([string]$item.fault_id) -or [string]::IsNullOrWhiteSpace($item.reason)) { throw 'Invalid independent fault evidence' }
            $seen[$item.fault_id] = $true
            Assert-SwitchHash $item.test_sha256
        }
    }
    if ($Ledger.PSObject.Properties['baseline_comparisons']) {
        if ($Ledger.baseline_comparisons -isnot [array]) { throw 'Invalid baseline comparison list' }
        foreach ($comparison in $Ledger.baseline_comparisons) {
            Assert-SwitchHash $comparison.evidence_sha256
            Assert-SwitchHash $comparison.previous_control_sha256
            Assert-SwitchHash $comparison.previous_qualification_sha256
            if ($approvals.ContainsKey($comparison.evidence_sha256) -or
                $comparison.before_commit -cnotmatch '^[0-9a-f]{40}$' -or
                $comparison.inherited_faults -isnot [array] -or !$comparison.inherited_faults.Count) { throw 'Invalid baseline comparison' }
            $approvals[$comparison.evidence_sha256] = $true
            $seen = @{}
            foreach ($id in $comparison.inherited_faults) {
                if (!$ids.ContainsKey([string]$id) -or $seen.ContainsKey([string]$id)) { throw 'Unknown or duplicate inherited fault' }
                $seen[$id] = $true
            }
        }
    }
}

function Assert-SwitchAcceptedBaseline($Baseline) {
    if ($Baseline.schema -ne 1 -or $Baseline.source_commit -notmatch '^[0-9a-f]{40}$' -or [string]::IsNullOrWhiteSpace($Baseline.directory) -or [string]::IsNullOrWhiteSpace($Baseline.qualification)) { throw 'Invalid accepted graphics baseline' }
    Assert-SwitchProfile $Baseline.components
}

function Resolve-SwitchLegacyPredecessor($Previous,[string]$ReferenceSha256,[string]$ReferenceFile) {
    if ([string]::IsNullOrWhiteSpace($ReferenceSha256)) { return $Previous }
    # Reconcile the exact owner-accepted B0 whose KMD digest was mistakenly
    # recorded as its qualification. Candidate trial/fault checks remain mandatory.
    $known='7ae14146116579392eb5dbfd07a5a404f629403c7719fb9b12063f5c98f40487'
    if ($ReferenceSha256 -cne $known) { throw 'Unknown legacy predecessor reference' }
    $file=Read-SwitchEvidence $ReferenceFile
    if ($file.Sha256 -cne $known) { throw 'Legacy predecessor reference changed' }
    $reference=$file.Data
    $effective=[pscustomobject]@{schema=1;source_commit=$reference.source_commit;directory=$reference.directory;
        components=$reference.components;qualification='previous-qualification.json';qualification_sha256=$known}
    $matched=$false
    foreach ($allowed in @($reference.registered_previous,$reference.device_previous,$effective)) {
        if ($Previous.source_commit -ceq $allowed.source_commit -and $Previous.directory -ceq $allowed.directory -and
            $Previous.qualification -ceq $allowed.qualification -and $Previous.qualification_sha256 -ceq $allowed.qualification_sha256 -and
            (Test-SwitchSameProfile $Previous.components $allowed.components)) { $matched=$true;break }
    }
    if (!$matched) { throw 'Legacy reconstruction does not match the exact recorded predecessor' }
    $parent=Split-Path ([IO.Path]::GetFullPath($ReferenceFile))
    foreach ($proof in $reference.provenance.PSObject.Properties) {
        if ((Get-FileHash -LiteralPath (Join-Path $parent $proof.Name)).Hash -ne $proof.Value) {
            throw 'Legacy predecessor provenance changed'
        }
    }
    foreach ($case in $reference.cases) {
        Assert-SwitchPassingCase $case
        if ((Get-FileHash -LiteralPath (Join-Path $parent $case.evidence_file)).Hash -ne $case.evidence_sha256) {
            throw 'Legacy predecessor hardware case changed'
        }
    }
    return $effective
}

function Assert-SwitchFaultHistory($Previous,$Current) {
    Assert-SwitchFaultLedger $Previous
    Assert-SwitchFaultLedger $Current
    foreach ($fault in $Previous.faults) {
        if ($fault.id -cnotin @($Current.faults.id)) { throw "Fault disappeared without a retained closure: $($fault.id)" }
    }
}

# A scoped repair binds a confirmed cause, reviewed signed build and matching
# native case while the broader fault stays open. Existing closure-based
# qualifications retain their original retests and separate working control.
function Assert-SwitchVerifiedFix($Ledger, $Evidence) {
    $binding = $Evidence.verified_fix
    if (!$binding) { throw 'Verified fix requires its closed causal fault' }
    if ($binding.PSObject.Properties['scope']) {
        $matches = @($Ledger.faults | Where-Object { $_.id -ceq $binding.fault_id -and $_.status -ceq 'open' })
        if ($matches.Count -ne 1) { throw 'Scoped repair requires its registered open causal fault' }
        $fix = $matches[0].verified_fix
        Assert-SwitchScopedFix $fix
        if ($fix.scope -cne $binding.scope -or $binding.output_required -isnot [bool] -or $fix.output_required -ne $binding.output_required) {
            throw 'Scoped repair qualification differs from its registered scope'
        }
        if ($fix.commit -ne $Evidence.source_commit -or !(Test-SwitchSameProfile $fix.components $Evidence.components)) {
            throw 'Scoped repair source or components differ from the registered repair'
        }
        if ($binding.evidence -isnot [array] -or $binding.evidence.Count -ne 3) { throw 'Scoped repair requires three bound evidence files' }
        foreach ($field in @('causal_evidence_sha256','code_review_sha256','build_sha256')) {
            Assert-SwitchHash $binding.$field
            if ($binding.$field -ne $fix.$field -or
                @($binding.evidence | Where-Object evidence_sha256 -EQ $binding.$field).Count -ne 1) {
                throw 'Scoped repair cause, review or build evidence differs from its registration'
            }
        }
        $proofHashes = @($binding.causal_evidence_sha256,$binding.code_review_sha256,$binding.build_sha256)
        if (@($proofHashes | Sort-Object -Unique).Count -ne 3 -or
            @($binding.evidence.evidence_sha256 | Sort-Object -Unique).Count -ne 3) { throw 'Scoped repair evidence files must be distinct' }
        Assert-SwitchHash $binding.case_sha256
        if ($binding.case_sha256 -in $proofHashes) { throw 'Scoped repair native case must be distinct from cause, review and build evidence' }
        $test = @($Evidence.cases | Where-Object evidence_sha256 -EQ $binding.case_sha256)
        if ($test.Count -ne 1 -or $test[0].before_boot -ne $Evidence.trial.boot_record -or
            $test[0].scenario -cne $binding.scope -or $test[0].original_trigger -isnot [bool] -or !$test[0].original_trigger) {
            throw 'Scoped repair requires its matching original input on the candidate boot'
        }
        $component = [string]$fix.component
        if ([string]::IsNullOrWhiteSpace($component) -or !$Evidence.components.PSObject.Properties[$component] -or
            !$test[0].loaded_components -or
            $test[0].loaded_components.PSObject.Properties[$component].Value -ne $Evidence.components.PSObject.Properties[$component].Value) {
            throw 'Scoped repair case did not load the repaired component'
        }
        return
    }
    $matches = @($Ledger.faults | Where-Object { $_.id -ceq $binding.fault_id -and $_.status -ceq 'closed' })
    if ($matches.Count -ne 1) { throw 'Verified fix requires its closed causal fault' }
    $fix = $matches[0].resolution
    if ($fix.commit -ne $Evidence.source_commit -or !(Test-SwitchSameProfile $fix.components $Evidence.components) -or
        $binding.causal_evidence_sha256 -ne $fix.causal_evidence_sha256) { throw 'Verified fix source, cause or components differ from closure' }
    $trial = @($Evidence.cases | Where-Object before_boot -eq $Evidence.trial.boot_record)
    $original = @($fix.original_scenario_runs | ForEach-Object { $_.evidence_sha256 })
    foreach ($run in $fix.original_scenario_runs) {
        if ($run.before_boot -ne $Evidence.trial.boot_record -or $run.after_boot -ne $Evidence.trial.boot_record -or
            @($trial | Where-Object evidence_sha256 -eq $run.evidence_sha256).Count -ne 1) {
            throw 'Verified fix requires the original retests on the candidate boot'
        }
    }
    $control = @($trial | Where-Object evidence_sha256 -eq $binding.control_sha256)
    if ($control.Count -ne 1 -or $binding.control_sha256 -in $original) { throw 'Verified fix needs a distinct working-path control on the candidate boot' }
}

# Compare the changed behavior on the selected profile and on the one-use desktop.
# The prior qualification anchors the profile. Its original tests need not have
# exercised the scenarios measured specifically for this promotion.
function Assert-SwitchPresentationComparison($Evidence, $Previous, $Comparison) {
    $controls = @{}
    if ($Evidence.baseline_cases -isnot [array] -or !$Evidence.baseline_cases.Count) { throw 'Missing matched baseline cases' }
    foreach ($control in $Evidence.baseline_cases) {
        Assert-SwitchPassingCase $control
        foreach ($field in @('output_verified','normal_exit','desktop_available')) {
            if ($control.$field -isnot [bool] -or !$control.$field) { throw "Baseline case lacks $field" }
        }
        if ($control.source_commit -cne $Previous.source_commit -or !(Test-SwitchSameProfile $control.components $Previous.components) -or
            $control.after_boot -ge $Evidence.trial.boot_record) { throw 'Baseline case has the wrong profile or boot' }
        if ([string]::IsNullOrWhiteSpace($control.scenario) -or $controls.ContainsKey($control.evidence_sha256)) { throw 'Missing scenario or duplicate baseline receipt' }
        $controls[$control.evidence_sha256] = $control
    }
    $used = @{}
    $candidateHashes = @{}
    foreach ($case in $Evidence.cases) {
        Assert-SwitchHash $case.baseline_case_sha256
        $control = $controls[$case.baseline_case_sha256]
        if (!$control -or $control.scenario -cne $case.scenario -or $case.before_boot -ne $Evidence.trial.boot_record) {
            throw 'Candidate case does not match its baseline scenario or trial boot'
        }
        if ($controls.ContainsKey($case.evidence_sha256) -or $candidateHashes.ContainsKey($case.evidence_sha256)) { throw 'Candidate needs a distinct hardware receipt' }
        if ($case.comparison_result -cne 'no-regression' -or [string]::IsNullOrWhiteSpace($case.comparison_reason)) { throw 'Missing passing comparison against the baseline case' }
        $used[$case.baseline_case_sha256] = $true
        $candidateHashes[$case.evidence_sha256] = $true
    }
    if ($used.Count -ne $controls.Count) { throw 'Baseline case has no candidate measurement' }

    $assessed = @{}
    if ($Comparison.fault_assessments -isnot [array]) { throw 'Missing inherited fault assessments' }
    foreach ($assessment in $Comparison.fault_assessments) {
        if ($assessment.fault_id -cnotin $Comparison.inherited_faults -or $assessed.ContainsKey($assessment.fault_id) -or
            $assessment.relation -cnotin @('disjoint','covered') -or [string]::IsNullOrWhiteSpace($assessment.reason) -or
            $assessment.test_sha256 -notin $candidateHashes.Keys) { throw 'Invalid fault assessment or missing candidate evidence' }
        $assessed[$assessment.fault_id] = $true
    }
    if ($assessed.Count -ne $Comparison.inherited_faults.Count) { throw 'Every inherited fault needs a scoped assessment' }
}

function Assert-SwitchOwnerApproval($Ledger, $Evidence, [string]$EvidenceSha256, [string]$Qualification, $Previous) {
    # The owner explicitly accepted this already published package. Pin the
    # original documents; an owner-manual label on another candidate grants nothing.
    $qualificationHash='8de331799e5715a4c176468e186ebc92c1e68aa04a84b8abae884e2bd328cc89'
    $approvalHash='40d00235fcaa440c4b49a69bd6ab364d6d97d29c7907d58ab65a35df98d7bfe5'
    $acceptance=$Evidence.acceptance
    if ($EvidenceSha256 -cne $qualificationHash -or
        $acceptance.mode -cne 'owner-manual' -or $acceptance.evidence_file -cne 'owner-acceptance.json' -or
        $acceptance.evidence_sha256 -cne $approvalHash -or
        $Evidence.source_commit -cne '87a1e88e32c09b8ea4fa76edf27b69c509b7b98e') {
        throw 'No registered owner approval for this exact qualification'
    }
    $saved=Read-SwitchEvidence $Qualification
    if ($saved.Sha256 -cne $qualificationHash) { throw 'Owner-approved qualification bytes changed' }
    $path=Join-Path ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($Qualification))) $acceptance.evidence_file
    $approval=Read-SwitchEvidence $path
    if ($approval.Sha256 -cne $approvalHash) { throw 'Owner approval receipt bytes changed' }
    $decision=$approval.Data
    if ($decision.schema -ne 1 -or $decision.decision -cne 'accept-baseline-and-publish' -or
        $decision.source_commit -cne $Evidence.source_commit -or
        $decision.previous_source_commit -cne $Evidence.base_commit -or
        !$Previous -or $Previous.source_commit -cne $Evidence.base_commit -or
        $decision.directory -cne $Evidence.directory -or
        !(Test-SwitchSameProfile $decision.components $Evidence.components)) {
        throw 'Owner approval differs from the selected source or components'
    }
    foreach ($fault in @($Ledger.faults | Where-Object status -ceq 'open')) {
        if ($fault.id -cnotin $decision.open_faults_retained) {
            throw "Owner approval does not cover new open fault: $($fault.id)"
        }
    }
    Assert-SwitchCaseFiles $Evidence $Qualification
}

function Assert-SwitchPromotion($Ledger, $Evidence, [string]$EvidenceSha256, $Candidate, [string]$Directory, $Previous, [string]$PreviousQualification, [string]$Qualification) {
    if ($EvidenceSha256 -cin @('ee411091ea1c35088a33334a0056f2e06fab6636767db13e4404afae075be1a7','bf103e058872af44299e7d7091dca958580fdabca4c40d3db154d02cf338c73c','9423e4f998cf3b3c6e0fbff87fcd61e348ce29199c5242455afdb18797b3fda6')) {
        Assert-SwitchOwnerDesktopSelection $Ledger $Evidence $EvidenceSha256 $Candidate $Directory $Previous $Qualification
        return
    }
    if ($Evidence.PSObject.Properties['legacy_predecessor_sha256']) {
        $Previous=Resolve-SwitchLegacyPredecessor $Previous $Evidence.legacy_predecessor_sha256 $PreviousQualification
    }
    Assert-SwitchFaultLedger $Ledger
    Assert-SwitchHash $EvidenceSha256
    if ($Evidence.schema -ne 1 -or $Evidence.change_kind -cnotin @('presentation','independent','verified-fix') -or $Evidence.source_commit -notmatch '^[0-9a-f]{40}$' -or $Evidence.base_commit -notmatch '^[0-9a-f]{40}$' -or $Evidence.changed_paths -isnot [array] -or !$Evidence.changed_paths.Count -or $Evidence.directory -ne $Directory -or [string]::IsNullOrWhiteSpace($Directory)) { throw 'Invalid candidate identity or change scope' }
    if (!(Test-SwitchSameProfile $Evidence.components $Candidate)) { throw 'Candidate artifacts differ from the hardware evidence' }
    $trial = $Evidence.trial
    # The owner permits battery-powered qualification. Preserve the actual
    # PowerLineStatus as evidence without making external power a prerequisite.
    if (!$trial -or $trial.one_time -isnot [bool] -or !$trial.one_time -or ($trial.gpu_code -isnot [int] -and $trial.gpu_code -isnot [long]) -or $trial.gpu_code -ne 0 -or $trial.power -cnotin @('Online','Offline','Unknown') -or !(Test-SwitchRecordId $trial.boot_record)) { throw 'The measured desktop must have Code 0 on a one-time boot with recorded power status' }
    if ($trial.PSObject.Properties['arm64x_implementation']) {
        Assert-SwitchArm64xImplementation $Evidence $Candidate $Directory
    }
    foreach ($name in (Get-SwitchDesktopComponents $trial)) {
        if (!$trial.loaded -or $trial.loaded.PSObject.Properties[$name].Value -ne $Candidate.PSObject.Properties[$name].Value) { throw "Loaded graphics component not confirmed: $name" }
    }
    $sys = $Evidence.system_log
    if (!$sys -or $sys.complete -isnot [bool] -or !$sys.complete -or !(Test-SwitchRecordId $sys.first_record) -or !(Test-SwitchRecordId $sys.last_record) -or $sys.last_record -lt $sys.first_record -or $sys.restarts -isnot [array]) { throw 'Missing or incomplete system restart interval' }
    if ($trial.boot_record -lt $sys.first_record -or $trial.boot_record -gt $sys.last_record) { throw 'The verified boot is outside the system interval' }
    if ($sys.boot_records -isnot [array] -or $trial.boot_record -notin $sys.boot_records -or $sys.abnormal_events -isnot [array]) { throw 'Missing boot and abnormal-shutdown inventory' }
    if ($sys.boot_records.Count -ne $sys.restarts.Count -or @($sys.boot_records|Sort-Object -Unique).Count -ne $sys.boot_records.Count) { throw 'Every boot needs one explanation' }
    foreach ($boot in $sys.boot_records) {
        if (!(Test-SwitchRecordId $boot) -or @($sys.restarts|Where-Object boot_record -eq $boot).Count -ne 1) { throw "Unexplained boot $boot" }
    }
    foreach ($restart in $sys.restarts) {
        if ($restart.explained -isnot [bool] -or !$restart.explained -or [string]::IsNullOrWhiteSpace($restart.cause) -or !(Test-SwitchRecordId $restart.boot_record) -or $restart.boot_record -lt $sys.first_record -or $restart.boot_record -gt $sys.last_record) { throw 'An unexplained or unbounded restart blocks promotion' }
        if ($restart.kind -cnotin @('controlled','diagnosed') -or $restart.system_records -isnot [array] -or !$restart.system_records.Count) { throw 'A restart needs corroborating system records' }
        if($restart.boot_record -eq $trial.boot_record -and $restart.kind -cne 'controlled'){throw 'The candidate qualification must use a clean controlled trial boot'}
        if($restart.kind -ceq 'diagnosed'){
            $resolved=@($Ledger.faults|Where-Object {$_.id -ceq $restart.fault_id -and $_.status -ceq 'closed'})
            if($resolved.Count -ne 1){throw 'A diagnosed restart needs its closed causal fault record'}
        }
        Assert-SwitchHash $restart.evidence_sha256
    }
    foreach ($event in $sys.abnormal_events) {
        $match=@($sys.restarts|Where-Object {$_.kind -ceq 'diagnosed' -and $_.boot_record -eq $event.boot_record -and $event.record -in $_.system_records})
        if ($event.id -notin @(41,6008) -or $match.Count -ne 1) { throw 'Unexplained abnormal-shutdown evidence' }
    }
    if ($Evidence.cases -isnot [array] -or !$Evidence.cases.Count) { throw 'Missing independent hardware test results' }
    foreach ($test in $Evidence.cases) { Assert-SwitchPassingCase $test }
    if ($Evidence.change_kind -ceq 'verified-fix') { Assert-SwitchVerifiedFix $Ledger $Evidence }
    $scopedRepair = $Evidence.change_kind -ceq 'verified-fix' -and $Evidence.verified_fix.PSObject.Properties['scope']
    if($Evidence.change_kind -cin @('presentation','verified-fix')){
        $requiredFields = @('normal_exit','desktop_available')
        if (!$scopedRepair -or $Evidence.verified_fix.output_required) { $requiredFields += 'output_verified' }
        foreach($test in $Evidence.cases){
            foreach($field in $requiredFields){
                if($test.$field -isnot [bool] -or !$test.$field){throw "Presentation qualification lacks $field"}
            }
        }
    }
    if ($trial.boot_record -notin @($Evidence.cases.before_boot)) { throw 'The selected one-time desktop was not tested' }
    if ($Evidence.acceptance.mode -ceq 'owner-manual') {
        Assert-SwitchOwnerApproval $Ledger $Evidence $EvidenceSha256 $Qualification $Previous
        return
    }
    $open = @($Ledger.faults | Where-Object status -ceq 'open')
    $comparison = @()
    if ($Ledger.PSObject.Properties['baseline_comparisons']) {
        $comparison = @($Ledger.baseline_comparisons | Where-Object evidence_sha256 -eq $EvidenceSha256)
    }
    if ($comparison.Count) {
        if ($scopedRepair) { throw 'Scoped repair must account for open faults via independent_qualifications' }
        if ($Evidence.change_kind -cnotin @('presentation','verified-fix')) { throw 'Baseline comparison requires presentation or verified-fix evidence' }
        if (!$Previous -or $Previous.source_commit -ne $Evidence.base_commit) { throw 'Baseline comparison requires the previous selected source' }
        $prior = Read-SwitchEvidence $PreviousQualification
        if ($prior.Sha256 -ne $Previous.qualification_sha256 -or $prior.Sha256 -ne $comparison[0].previous_qualification_sha256 -or $prior.Data.source_commit -ne $Previous.source_commit -or
            !(Test-SwitchSameProfile $prior.Data.components $Previous.components)) { throw 'Baseline comparison differs from the accepted qualification' }
        $working = @($prior.Data.cases | Where-Object evidence_sha256 -eq $comparison[0].previous_control_sha256)
        if ($working.Count -ne 1 -or $working[0].before_boot -ne $prior.Data.trial.boot_record) { throw 'Missing working control from the previous baseline' }
        Assert-SwitchPassingCase $working[0]
        if ($Evidence.change_kind -ceq 'presentation') {
            Assert-SwitchPresentationComparison $Evidence $Previous $comparison[0]
        } else {
            foreach ($field in @('output_verified','normal_exit','desktop_available')) {
                if ($working[0].$field -isnot [bool] -or !$working[0].$field) { throw "Previous baseline control lacks $field" }
            }
            if ($working[0].evidence_sha256 -eq $Evidence.verified_fix.control_sha256) { throw 'The candidate control must have its own hardware receipt' }
        }
        if ($sys.abnormal_events.Count -or @($sys.restarts|Where-Object kind -cne 'controlled').Count) { throw 'An abnormal candidate interval cannot qualify a baseline comparison' }
        foreach ($fault in $open) {
            if ($fault.id -cnotin $comparison[0].inherited_faults) { throw "New open fault outside the baseline comparison: $($fault.id)" }
        }
        return
    }
    if (!$open.Count) { return }
    $ids = $open.id -join ', '
    $presentationFaults=@($open|Where-Object {
        'presentation' -in $_.affected_scopes -or 'wddm' -in $_.affected_scopes -or 'gpu-synchronization' -in $_.affected_scopes
    })
    if ($Evidence.change_kind -ceq 'presentation' -and $presentationFaults.Count) {
        throw ('Open faults block presentation promotion without a scoped baseline comparison: '+($presentationFaults.id -join ', '))
    }
    foreach($file in $Evidence.changed_paths){
        if ($file -like 'tegra-x1-wddm/docs/*') { continue }
        if ($Evidence.change_kind -ceq 'independent' -and $file -match '(^|/)(tgd3d_(dxgi[^/]*|entry|cmd|runtime_queue)\.cpp|present\.c|panel_(scanout|vidpn)\.c|submit(_ddi)?\.c|adapter_reset\.c|reset_backend\.c|[^/]*swapchain[^/]*|[^/]*presenter[^/]*)$|(^|/)wsi/') { throw "Presentation source cannot use an independent qualification: $file" }
    }
    $approval = @($Ledger.independent_qualifications | Where-Object evidence_sha256 -eq $EvidenceSha256)
    if ($approval.Count -ne 1) { throw "Open faults require a ledger-bound independent qualification: $ids" }
    foreach ($fault in $open) {
        $basis = @($approval[0].independence | Where-Object fault_id -ceq $fault.id)
        if ($basis.Count -ne 1 -or $basis[0].test_sha256 -notin @($Evidence.cases.evidence_sha256)) { throw "Missing independently tested separation from $($fault.id)" }
    }
}

function Read-SwitchEvidence([string]$Path) {
    if ([string]::IsNullOrWhiteSpace($Path) -or ![IO.File]::Exists($Path)) { throw 'New baseline promotion requires a hardware qualification file' }
    # Hash and parse the very same bytes for the exception in the fault ledger.
    $bytes = [IO.File]::ReadAllBytes($Path)
    $sha = [Security.Cryptography.SHA256]::Create()
    try { $hash = [BitConverter]::ToString($sha.ComputeHash($bytes)).Replace('-','').ToLowerInvariant() } finally { $sha.Dispose() }
    $text = [Text.Encoding]::UTF8.GetString($bytes).TrimStart([char]0xfeff)
    $data = $text | ConvertFrom-Json -ErrorAction Stop
    return [pscustomobject]@{ Data=$data; Sha256=$hash }
}

function Assert-SwitchCaseFiles($Evidence,[string]$Qualification) {
    $parent=[IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($Qualification))
    $records = @($Evidence.cases) + @($Evidence.system_log.restarts)
    if ($Evidence.trial.arm64x_implementation) { $records += $Evidence.trial.arm64x_implementation }
    if ($Evidence.PSObject.Properties['baseline_cases']) { $records += @($Evidence.baseline_cases) }
    if ($Evidence.change_kind -ceq 'verified-fix' -and $Evidence.verified_fix.PSObject.Properties['scope']) {
        $records += @($Evidence.verified_fix.evidence)
    }
    if ($Evidence.acceptance.mode -ceq 'owner-manual') { $records += $Evidence.acceptance }
    foreach($record in $records){
        if ($record.evidence_file -notmatch '^[a-z0-9][a-z0-9_./-]*$' -or $record.evidence_file.Split('/') -contains '..') { throw 'A qualification record needs a relative evidence file' }
        $path=Join-Path $parent $record.evidence_file
        if (![IO.File]::Exists($path) -or (Get-FileHash -LiteralPath $path).Hash -ne $record.evidence_sha256) { throw "Missing or mismatched hardware evidence: $($record.evidence_file)" }
    }
}

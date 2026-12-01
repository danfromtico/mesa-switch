param([Parameter(Mandatory)][string]$Root,[Parameter(Mandatory)][string]$PolicyRevision,[Parameter(Mandatory)][string]$ApprovalHash,[Parameter(Mandatory)][string]$SelectionHash)
$ErrorActionPreference='Stop'
. "$Root\TrialCommon.ps1"
if((Digest "$Root\owner-acceptance.json") -ne $ApprovalHash -or (Digest "$Root\selected-baseline.json") -ne $SelectionHash){throw 'Owner decision or selected identity changed'}
$decision=Get-Content "$Root\owner-acceptance.json" -Raw -Encoding UTF8|ConvertFrom-Json
$selected=Get-Content "$Root\selected-baseline.json" -Raw -Encoding UTF8|ConvertFrom-Json
if($decision.decision -ne 'accept-baseline-and-publish' -or $decision.owner_statements -notcontains '不用走流程了，我确认通过了' -or $decision.source_commit -ne $selected.source_commit -or $selected.directory -ne $candidate){throw 'Owner decision does not authorize this selection'}
if(Test-Path "$Root\owner-permanent-result.json"){throw 'Existing owner acceptance result'}
$before=State
if($before.boot -ne 135149 -or $before.code -ne 0 -or $before.directory -ne $candidate -or $before.permanent -or !$before.one_time -or $before.token -ne 0){throw 'The accepted live candidate changed'}
RequireProfile $candidate $selected.components
$policyRoot=Join-Path $env:ProgramFiles 'SwitchWOA-GpuBoot'
& "$Root\owner-policy\Install-GraphicsBootPolicy.ps1" -SourceDirectory "$Root\owner-policy" -ManifestSha256 $PolicyRevision|Out-Null
. "$Root\owner-policy\Baseline-Device.ps1"
. "$Root\owner-policy\Baseline-Promotion.ps1"
$mutex=[Threading.Mutex]::new($false,'Global\SwitchWOA-GraphicsBootPolicy')
$locked=$false;$service=$null
try{
 try{$locked=$mutex.WaitOne([TimeSpan]::FromSeconds(30))}catch [Threading.AbandonedMutexException]{$locked=$true}
 if(!$locked){throw 'Another graphics policy operation is running'}
 $snapshot=Get-SwitchPolicySnapshot $policyRoot
 if($snapshot.Revision -ne $PolicyRevision){throw 'Installed policy revision changed'}
 $service=[Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Services\tegragpurender',$true)
 Complete-SwitchGrantReceipt $policyRoot $service
 $previous=Read-SwitchPolicyJson (Join-Path $policyRoot 'last-accepted.json')
 Assert-SwitchAcceptedBaseline $previous
 if($previous.source_commit -ne $decision.previous_source_commit -or $previous.directory -ne $base){throw 'Previous accepted baseline changed'}
 $live=Get-SwitchInstalledProfile $candidate @($selected.components.PSObject.Properties.Name)
 if(!(Test-SwitchSameProfile $live $selected.components)){throw 'Live components changed'}
 $current=State
 if($current.boot -ne 135149 -or $current.code -ne 0 -or $current.permanent -or !$current.one_time -or $current.token -ne 0){throw 'Live trial changed during acceptance'}
 foreach($leaf in @('TegraGpuD3DVk.dll','libvulkan_nouveau.dll','tg_nvk_arm64.dll')){
  $path="$candidate\app\$leaf"
  $matches=@($current.modules|Where-Object {$_.process -eq 'dwm' -and $_.path -ieq $path -and $_.sha256 -eq $selected.components.$leaf})
  if($matches.Count -ne 1){throw "Selected DWM component is not loaded: $leaf"}
 }
 Save-SwitchRollbackProfile $policyRoot $previous
 $next=[pscustomobject]@{schema=1;source_commit=$selected.source_commit;directory=$candidate;components=$live;qualification=$selected.qualification;qualification_sha256=$selected.qualification_sha256;boot_record=$current.boot;qualification_boot_record=134966;acceptance=$selected.acceptance}
 Assert-SwitchAcceptedBaseline $next
 Write-SwitchPolicyText "$Root\owner-permanent-before.json" (@{before=$current;previous=$previous;next=$next;decision_sha256=$ApprovalHash}|ConvertTo-Json -Depth 15)
 Initialize-SwitchGrantRename
 $renew=Get-ScheduledTask SwitchGpuRenewVerifiedBoot -ErrorAction SilentlyContinue
 if($renew){throw 'Unexpected renewal task is present'}
 $delayed=Get-ScheduledTask Tgd3dDefaultEnable -ErrorAction SilentlyContinue
 if($delayed){if($delayed.State -eq 'Running'){throw 'Desktop activation is running'};Disable-ScheduledTask Tgd3dDefaultEnable|Out-Null}
 $service.DeleteSubKey('AllowNativeBoot',$false)
 $service.DeleteSubKey('AllowDesktopStart',$false)
 $service.Flush()
 if([IO.File]::Exists($token)){[IO.File]::Delete($token)}
 $images=$live.'tegragpurender.sys'+'/'+$live.'TegraGpuD3DVk.dll'+'/'+$live.'libvulkan_nouveau.dll'
 Publish-SwitchPreparedGrant $service $policyRoot $next $images $PolicyRevision
 Complete-SwitchGrantReceipt $policyRoot $service
 $grant=$service.OpenSubKey('AllowNativeBoot',$true)
 try{$grant.SetValue('OwnerApprovalSha256',$ApprovalHash);$grant.SetValue('AcceptanceMode','OwnerManual');$grant.Flush()}finally{$grant.Dispose()}
 $after=State
 if(!$after.permanent -or $after.one_time -or $null -ne $after.token -or $after.code -ne 0 -or $after.boot -ne $before.boot -or $after.directory -ne $candidate){throw 'Permanent selection verification failed'}
 $accepted=Read-SwitchPolicyJson (Join-Path $policyRoot 'last-accepted.json')
 if($accepted.source_commit -ne $selected.source_commit -or !(Test-SwitchSameProfile $accepted.components $live)){throw 'Accepted receipt mismatch'}
 $result=@{mode='OwnerManual';owner_approval_sha256=$ApprovalHash;before=$before;after=$after;accepted=$accepted;policy_revision=$PolicyRevision;rollback=Get-SwitchRollbackPath $policyRoot $base;utc=[DateTime]::UtcNow.ToString('o');reboot_performed=$false}
 Write-SwitchPolicyText "$candidate\accepted-baseline.json" ($accepted|ConvertTo-Json -Depth 12)
 Write-SwitchPolicyText "$Root\owner-permanent-result.json" ($result|ConvertTo-Json -Depth 16)
 $result|ConvertTo-Json -Depth 16
}finally{if($service){$service.Dispose()};if($locked){$mutex.ReleaseMutex()};$mutex.Dispose()}

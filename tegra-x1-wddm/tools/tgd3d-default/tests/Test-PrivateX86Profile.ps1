# SPDX-License-Identifier: MIT
# Synthetic host files and registration values; no registry or GPU access.
$ErrorActionPreference='Stop'
. (Join-Path $PSScriptRoot '../Baseline-Promotion.ps1')
. (Join-Path $PSScriptRoot '../Baseline-Device.ps1')
$checks=0
function Check([bool]$Value,[string]$What) {
    if(!$Value){throw $What};$script:checks++
}
function Reject([scriptblock]$Action,[string]$Expected) {
    $rejected=$false
    try{& $Action}catch{if(!$_.Exception.Message.Contains($Expected)){throw};$rejected=$true}
    Check $rejected ('Expected rejection: '+$Expected)
}
function Clone($Value){$Value|ConvertTo-Json -Depth 10|ConvertFrom-Json}
$fixture=Join-Path ([IO.Path]::GetTempPath()) ('switch-private-x86-'+[guid]::NewGuid().ToString('N'))
try {
    [void][IO.Directory]::CreateDirectory((Join-Path $fixture 'app'))
    [void][IO.Directory]::CreateDirectory((Join-Path $fixture 'private-x86'))
    $native=Join-Path (Join-Path $fixture 'app') 'TegraGpuD3DVk.dll'
    $umd=Join-Path (Join-Path $fixture 'private-x86') 'TegraGpuD3DVk.dll'
    $icd=Join-Path (Join-Path $fixture 'private-x86') 'libvulkan_nouveau.dll'
    [IO.File]::WriteAllText($native,'synthetic native/EC implementation')
    [IO.File]::WriteAllText($umd,'synthetic x86 implementation')
    [IO.File]::WriteAllText($icd,'synthetic x86 ICD')
    $names=@('private-x86/TegraGpuD3DVk.dll','private-x86/libvulkan_nouveau.dll')
    $live=Get-SwitchInstalledProfile $fixture (@('TegraGpuD3DVk.dll')+$names)
    Check ($live.'TegraGpuD3DVk.dll' -ne $live.PSObject.Properties[$names[0]].Value) 'Private UMD must not resolve to the native basename'
    Check ($live.PSObject.Properties[$names[0]].Value -eq (Get-FileHash $umd).Hash.ToLowerInvariant()) 'Actual private UMD hash'
    Check ($live.PSObject.Properties[$names[1]].Value -eq (Get-FileHash $icd).Hash.ToLowerInvariant()) 'Actual private ICD hash'
    $base=[pscustomobject]@{'tegragpurender.sys'=('a'*64);'TegraGpuD3DVk.dll'=$live.'TegraGpuD3DVk.dll';
        'libvulkan_nouveau.dll'=('b'*64);'tg_d3d_arm64.dll'=('c'*64);'tg_d3d_x64.dll'=('d'*64);
        'tg_nvk_arm64.dll'=('e'*64);'tg_nvk_x64.dll'=('f'*64);'nv_acr_ucode_prod.bin'=('1'*64)}
    Assert-SwitchProfile $base;Check (Test-SwitchSameProfile $base (Clone $base)) 'Legacy profile remains valid'
    $candidate=Clone $base
    foreach($name in $names){$candidate|Add-Member -NotePropertyName $name -NotePropertyValue $live.PSObject.Properties[$name].Value}
    Assert-SwitchProfile $candidate;Check (Test-SwitchSameProfile $candidate (Clone $candidate)) 'Extended profile roundtrip'
    $partial=Clone $candidate;$partial.PSObject.Properties.Remove($names[1])
    Reject {Assert-SwitchProfile $partial} 'tracked together'
    foreach($bad in @('private-x86/../app/TegraGpuD3DVk.dll','private-x86/other.dll','other/TegraGpuD3DVk.dll','private-x86\TegraGpuD3DVk.dll')){
        Reject {Get-SwitchInstalledProfile $fixture @($bad)} 'Invalid component name'
        $wrong=Clone $base;$wrong|Add-Member -NotePropertyName $bad -NotePropertyValue ('0'*64)
        Reject {Assert-SwitchProfile $wrong} 'Unexpected graphics component name'
    }
    [IO.File]::WriteAllText($umd,'changed private bytes')
    $changed=Clone $candidate;$changed.PSObject.Properties[$names[0]].Value=(Get-SwitchInstalledProfile $fixture @($names[0])).PSObject.Properties[$names[0]].Value
    Check (!(Test-SwitchSameProfile $candidate $changed)) 'Private byte replacement invalidates the accepted identity'
    $slots=@($native,$native,$native,'unchanged-compatibility-stub.dll')
    Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true @($umd) 'MultiString';$checks++
    Assert-SwitchPrivateX86Registration $fixture $base @('legacy-stub',$native,$native,'legacy-stub') $false @() '';$checks++
    $wrongSlots=@('old-native-d3d9.dll',$native,$native,'unchanged-compatibility-stub.dll')
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $wrongSlots $true @($umd) 'MultiString'} 'registration differs'
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $slots $false @() ''} 'registration differs'
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true @($native) 'MultiString'} 'registration differs'
    Reject {Assert-SwitchPrivateX86Registration $fixture $candidate $slots $true @($umd) 'String'} 'registration differs'
    $loaded=[pscustomobject]@{};foreach($name in $names){$loaded|Add-Member -NotePropertyName $name -NotePropertyValue $candidate.PSObject.Properties[$name].Value}
    $case=[pscustomobject]@{client_abi='x86';passed=$true;before_boot=44;after_boot=44;output_verified=$true;normal_exit=$true;loaded_components=$loaded}
    $e=[pscustomobject]@{directory=$fixture;trial=[pscustomobject]@{boot_record=44};cases=@($case)}
    Assert-SwitchChangedComponentLoads $base $candidate $e;$checks++
    foreach($field in @('client_abi','normal_exit','output_verified','after_boot')){
        $bad=Clone $e
        $bad.cases[0].$field=switch($field){'client_abi'{'x64'};'after_boot'{45};default{$false}}
        Reject {Assert-SwitchChangedComponentLoads $base $candidate $bad} 'No test on the candidate boot'
    }
    $bad=Clone $e;$bad.cases[0].loaded_components.PSObject.Properties[$names[1]].Value='0'*64
    Reject {Assert-SwitchChangedComponentLoads $base $candidate $bad} 'No test on the candidate boot'
    Reject {Assert-SwitchChangedComponentLoads $candidate $base $e} 'retain the tracked private x86'
    'PASS: '+$checks+' private-x86 identity, registration and actual-client qualification checks; host-only synthetic controls'
} finally {
    if([IO.Directory]::Exists($fixture)){Remove-Item -LiteralPath $fixture -Recurse -Force}
}

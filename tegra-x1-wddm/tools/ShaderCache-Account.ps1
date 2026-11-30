param(
    [Parameter(Mandatory=$true)][ValidateSet('Install','Inspect','Remove')][string]$Mode,
    [int]$DwmPid = 0,
    [string]$InputReceipt,
    [Parameter(Mandatory=$true)][string]$ReceiptPath
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# An explicit, account-private fallback for a DWM account without LocalAppData.
# Never modify SYSTEM's profile, a global cache environment variable, or an
# existing directory/key. Remove is only for a new mapping created by Install,
# after the candidate consumers have stopped or the prior driver is restored.
if (Test-Path -LiteralPath $ReceiptPath) { throw 'Receipt already exists' }
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Administrator required' }
$machine = [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine','Registry64')
$record = [ordered]@{mode=$Mode; time=[DateTime]::UtcNow.ToString('o'); complete=$false}
function Save-Receipt {
    $text = $record | ConvertTo-Json -Depth 12
    [IO.File]::WriteAllText($ReceiptPath, $text, (New-Object Text.UTF8Encoding($false)))
}
function Read-State([string]$Directory, [string]$Key) {
    $item = Get-Item -LiteralPath $Directory -Force
    if (!$item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Cache root is not a plain directory' }
    $reg = $machine.OpenSubKey($Key, $false)
    if (!$reg) { throw 'Account mapping missing' }
    try {
        if ($reg.GetValueKind('Directory') -ne [Microsoft.Win32.RegistryValueKind]::String) { throw 'Wrong mapping type' }
        $mapped = $reg.GetValue('Directory', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        if ($mapped -cne $Directory) { throw 'Account mapping differs' }
        return [ordered]@{
            directory=$Directory; key=$Key; mapped=$mapped
            directory_sddl=$item.GetAccessControl().GetSecurityDescriptorSddlForm('All')
            registry_sddl=$reg.GetAccessControl().GetSecurityDescriptorSddlForm('All')
        }
    } finally { $reg.Dispose() }
}
try {
    if ($Mode -eq 'Remove') {
        if (!$InputReceipt) { throw 'Install receipt required' }
        $installed = Get-Content -LiteralPath $InputReceipt -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($installed.mode -ne 'Install' -or !$installed.complete) { throw 'Not a completed install receipt' }
        $sid = [string]$installed.sid
    } else {
        if ($DwmPid -le 0) { throw 'Actual DWM PID required' }
        $process = Get-CimInstance Win32_Process -Filter "ProcessId=$DwmPid"
        if (!$process -or $process.Name -ine 'dwm.exe') { throw 'Process is not DWM' }
        $owner = Invoke-CimMethod -InputObject $process -MethodName GetOwnerSid
        if ($owner.ReturnValue -ne 0) { throw 'DWM SID query failed' }
        $sid = [string]$owner.Sid
        $record.dwm = @{pid=$DwmPid; creation=$process.CreationDate.ToUniversalTime().ToString('o'); session=$process.SessionId}
    }
    if ($sid -notmatch '^S-1-5-90-0-[0-9]+$') { throw 'Expected a DWM virtual-account SID' }
    $parent = Join-Path $env:ProgramData 'SwitchWOA'
    $directory = Join-Path $parent ('ShaderCache-' + $sid)
    $key = 'SOFTWARE\SwitchWOA\ShaderCacheAccounts\' + $sid
    $record.sid=$sid; $record.directory=$directory; $record.key=$key
    if ($Mode -eq 'Remove') {
        if ($installed.directory -cne $directory -or $installed.key -cne $key) { throw 'Receipt location mismatch' }
        $state = Read-State $directory $key
        if ($state.directory_sddl -cne $installed.state.directory_sddl -or
            $state.registry_sddl -cne $installed.state.registry_sddl) { throw 'Private root/mapping ACL changed; preserve for inspection' }
        $record.before=$state; Save-Receipt
        $machine.DeleteSubKeyTree($key, $true)
        [IO.Directory]::Delete($directory, $true)
        $record.complete=$true; Save-Receipt
        return
    }
    if ($Mode -eq 'Inspect') {
        $record.state=Read-State $directory $key
        $record.complete=$true; Save-Receipt
        return
    }
    foreach ($ancestor in @($env:ProgramData,$parent)) {
        $item=Get-Item -LiteralPath $ancestor -Force
        if (!$item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Cache parent is not a plain existing directory' }
    }
    $existing=$machine.OpenSubKey($key,$false)
    if ($existing) { $existing.Dispose(); throw 'Account mapping already exists; use Inspect' }
    if (Test-Path -LiteralPath $directory) { throw 'Private directory already exists; refusing to change it' }
    # No DELETE right on the root for DWM. Descendants inherit Modify; only
    # SYSTEM/Administrators may replace the root or change its permissions.
    $sddl="O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;0x1201bf;;;$sid)(A;OICIIO;0x1301bf;;;$sid)"
    $record.requested_sddl=$sddl; Save-Receipt
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
public static class ShaderCachePrivateDirectory {
    [StructLayout(LayoutKind.Sequential)] struct Attributes { public int Length; public IntPtr Security; public int Inherit; }
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool ConvertStringSecurityDescriptorToSecurityDescriptor(string text, uint revision, out IntPtr sd, out uint size);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool CreateDirectory(string path, ref Attributes attrs);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr memory);
    public static void Create(string path, string sddl) {
        IntPtr sd; uint size;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptor(sddl, 1, out sd, out size)) throw new Win32Exception(Marshal.GetLastWin32Error());
        try {
            Attributes attrs = new Attributes { Length=Marshal.SizeOf(typeof(Attributes)), Security=sd };
            if (!CreateDirectory(path, ref attrs)) throw new Win32Exception(Marshal.GetLastWin32Error());
        } finally { LocalFree(sd); }
    }
}
'@
    $created=$false; $keyCreated=$false
    try {
        [ShaderCachePrivateDirectory]::Create($directory,$sddl); $created=$true
        $security=New-Object Security.AccessControl.RegistrySecurity
        $security.SetSecurityDescriptorSddlForm("O:BAG:BAD:P(A;CI;KA;;;SY)(A;CI;KA;;;BA)(A;CI;KR;;;$sid)")
        $reg=$machine.CreateSubKey($key,[Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,[Microsoft.Win32.RegistryOptions]::None,$security)
        $keyCreated=$true
        try { $reg.SetValue('Directory',$directory,[Microsoft.Win32.RegistryValueKind]::String) } finally { $reg.Dispose() }
        $record.state=Read-State $directory $key
        $record.complete=$true; Save-Receipt
    } catch {
        if ($keyCreated) { $machine.DeleteSubKeyTree($key,$true) }
        if ($created) { [IO.Directory]::Delete($directory,$true) }
        throw
    }
} catch {
    $record.error=$_.ToString(); Save-Receipt; throw
} finally { $machine.Dispose() }

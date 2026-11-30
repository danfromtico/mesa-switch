# SPDX-License-Identifier: MIT
# Usage: tgd3d-run.cmd -fps30|-fps60|-fps0 program.exe [program arguments]
# No param block: the short -fpsN spelling belongs to this launcher.
$ErrorActionPreference='Stop'
$launchArgs=@($args)
function Usage {
    [Console]::Error.WriteLine('Usage: tgd3d-run.cmd -fpsN program.exe [arguments]')
    [Console]::Error.WriteLine('N: 0 = unlimited; 1..1000 = optional FPS ceiling. VSync stays under application control.')
}
function Quote-ProcessArgument([string]$value) {
    # Windows argv quoting: double backslashes preceding quotes and the final
    # quote. UseShellExecute=false keeps shell metacharacters literal.
    $escaped=[regex]::Replace($value,'(\\*)"','$1$1\"')
    $escaped=[regex]::Replace($escaped,'(\\+)$','$1$1')
    return '"'+$escaped+'"'
}
if($launchArgs.Count -lt 2 -or $launchArgs[0] -cnotmatch '^-fps([0-9]+)$') {
    Usage
    exit 64
}
[uint32]$limit=0
if(![uint32]::TryParse($Matches[1],[ref]$limit) -or $limit -gt 1000) {
    Usage
    exit 64
}
try {
    $exe=[IO.Path]::GetFullPath([string]$launchArgs[1])
    if(![IO.File]::Exists($exe)) { throw "Program does not exist: $exe" }
    $start=[Diagnostics.ProcessStartInfo]::new($exe)
    $start.UseShellExecute=$false
    $start.WorkingDirectory=[IO.Path]::GetDirectoryName($exe)
    $childArgs=@(for($i=2;$i -lt $launchArgs.Count;$i++) { Quote-ProcessArgument ([string]$launchArgs[$i]) })
    $start.Arguments=[string]::Join(' ',$childArgs)
    $start.EnvironmentVariables['TGD3D_MAX_FPS']=$limit.ToString([Globalization.CultureInfo]::InvariantCulture)
    $child=[Diagnostics.Process]::Start($start)
    try {
        $null=$child.Handle
        $child.WaitForExit()
        $result=$child.ExitCode
    } finally { $child.Dispose() }
    exit $result
} catch {
    [Console]::Error.WriteLine($_.Exception.Message)
    exit 1
}

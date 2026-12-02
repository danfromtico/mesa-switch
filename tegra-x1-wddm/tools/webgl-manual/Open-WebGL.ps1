param([switch]$Software)
$ErrorActionPreference='Stop'
$edge=Join-Path ${env:ProgramFiles(x86)} 'Microsoft\Edge\Application\msedge.exe'
if(!(Test-Path -LiteralPath $edge)){throw 'Microsoft Edge was not found.'}
$fixture=Join-Path $PSScriptRoot 'browser-fixture.html'
if(!(Test-Path -LiteralPath $fixture)){throw 'Keep browser-fixture.html next to this script.'}
$uri=([uri]$fixture).AbsoluteUri
$profileDirectory=Join-Path $PSScriptRoot ('profiles\'+[guid]::NewGuid().ToString('N'))
$edgeArguments='--user-data-dir="'+$profileDirectory+'" --no-first-run --no-default-browser-check --disable-background-mode '
if($Software){$edgeArguments+='--use-gl=angle --use-angle=d3d11-warp --disable-gpu-compositing '}
$edgeArguments+='--app="'+$uri+'"'
$start=[Diagnostics.ProcessStartInfo]::new($edge,$edgeArguments)
$start.UseShellExecute=$false
$start.WorkingDirectory=$PSScriptRoot
$start.EnvironmentVariables['TGD3D_MAX_FPS']='0'
$start.EnvironmentVariables['TGD3D_WDDM20_APPLICATION']='1'
$start.EnvironmentVariables['TGD3D_FL11_1_APPLICATION']='1'
$process=[Diagnostics.Process]::Start($start)
$process.Dispose()
# Exit immediately. No ETW, SSH, polling, process watcher or automatic restart.
